/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L

#include "sim/campaign.h"
#include "sim/endless.h"
#include "sim/persist.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef RVN_TEST_TMP_DIR
#define RVN_TEST_TMP_DIR "."
#endif

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(EXIT_FAILURE); \
} } while (0)

struct raw_file {
    uint8_t *bytes;
    size_t len;
};

static void *allocate(size_t size)
{
    void *p = calloc(1, size);
    CHECK(p != NULL);
    return p;
}

static char *join_path(const char *dir, const char *name)
{
    size_t cap = strlen(dir) + strlen(name) + 2;
    char *path = allocate(cap);
    int n = snprintf(path, cap, "%s/%s", dir, name);
    CHECK(n >= 0 && (size_t)n < cap);
    return path;
}

static int is_dot_entry(const char *name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

static char *make_tmp_dir(void)
{
    CHECK(mkdir(RVN_TEST_TMP_DIR, 0777) == 0 || errno == EEXIST);
    char *dir = join_path(RVN_TEST_TMP_DIR, "endless-core-XXXXXX");
    CHECK(mkdtemp(dir) != NULL);
    return dir;
}

static void remove_tmp_dir(const char *dir)
{
    DIR *stream = opendir(dir);
    CHECK(stream != NULL);
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(stream);
        if (!entry) {
            CHECK(errno == 0);
            break;
        }
        if (is_dot_entry(entry->d_name)) continue;
        char *path = join_path(dir, entry->d_name);
        struct stat st;
        CHECK(lstat(path, &st) == 0);
        if (S_ISDIR(st.st_mode)) remove_tmp_dir(path);
        else CHECK(unlink(path) == 0);
        free(path);
    }
    CHECK(closedir(stream) == 0);
    CHECK(rmdir(dir) == 0);
}

static struct raw_file read_raw_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    CHECK(fseek(f, 0, SEEK_END) == 0);
    long end = ftell(f);
    CHECK(end >= 0 && (uintmax_t)end <= SIZE_MAX);
    CHECK(fseek(f, 0, SEEK_SET) == 0);
    struct raw_file raw = { .len = (size_t)end };
    raw.bytes = allocate(raw.len ? raw.len : 1);
    CHECK(fread(raw.bytes, 1, raw.len, f) == raw.len);
    CHECK(fclose(f) == 0);
    return raw;
}

static void write_raw_file(const char *path, const struct raw_file *raw)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    CHECK(fwrite(raw->bytes, 1, raw->len, f) == raw->len);
    CHECK(fclose(f) == 0);
}

static void flip_byte(const char *path, size_t offset)
{
    struct raw_file raw = read_raw_file(path);
    CHECK(offset < raw.len);
    raw.bytes[offset] ^= 1u;
    write_raw_file(path, &raw);
    free(raw.bytes);
}

static uint32_t crc32_ieee(const char *data, size_t len)
{
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint8_t)data[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1u) ? UINT32_C(0xedb88320) : 0u);
    }
    return crc ^ UINT32_MAX;
}

static void zip_u16(FILE *f, uint16_t value)
{
    CHECK(fputc(value & 0xff, f) != EOF);
    CHECK(fputc(value >> 8, f) != EOF);
}

static void zip_u32(FILE *f, uint32_t value)
{
    zip_u16(f, (uint16_t)value);
    zip_u16(f, (uint16_t)(value >> 16));
}

static void zip_member_fields(FILE *f, uint32_t crc, uint32_t size,
                              uint16_t name_len)
{
    zip_u16(f, 20); /* version needed */
    zip_u16(f, 0);  /* flags */
    zip_u16(f, 0);  /* stored method */
    zip_u16(f, 0);  /* time */
    zip_u16(f, 33); /* 1980-01-01 */
    zip_u32(f, crc);
    zip_u32(f, size);
    zip_u32(f, size);
    zip_u16(f, name_len);
    zip_u16(f, 0);  /* extra field length */
}

static void write_stored_zip(const char *path, const char *name, const char *data)
{
    size_t name_len = strlen(name), len = strlen(data);
    CHECK(name_len <= UINT16_MAX && len <= UINT32_MAX - 30u - name_len);
    uint32_t crc = crc32_ieee(data, len);
    uint32_t central_offset = 30u + (uint32_t)name_len + (uint32_t)len;
    uint32_t central_size = 46u + (uint32_t)name_len;
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);

    zip_u32(f, UINT32_C(0x04034b50));
    zip_member_fields(f, crc, (uint32_t)len, (uint16_t)name_len);
    CHECK(fwrite(name, 1, name_len, f) == name_len);
    CHECK(fwrite(data, 1, len, f) == len);

    zip_u32(f, UINT32_C(0x02014b50));
    zip_u16(f, 20); /* version made by */
    zip_member_fields(f, crc, (uint32_t)len, (uint16_t)name_len);
    zip_u16(f, 0); /* comment length */
    zip_u16(f, 0); /* starting disk */
    zip_u16(f, 0); /* internal attributes */
    zip_u32(f, 0); /* external attributes */
    zip_u32(f, 0); /* local header offset */
    CHECK(fwrite(name, 1, name_len, f) == name_len);

    zip_u32(f, UINT32_C(0x06054b50));
    zip_u16(f, 0);
    zip_u16(f, 0);
    zip_u16(f, 1);
    zip_u16(f, 1);
    zip_u32(f, central_size);
    zip_u32(f, central_offset);
    zip_u16(f, 0);
    CHECK(fclose(f) == 0);
}

struct vanilla_result {
    uint64_t campaign, combat;
    struct raw_file snapshot;
};

static struct vanilla_result run_vanilla(const char *rvm_path)
{
    struct rvn_endless_gate_result gate;
    CHECK(rvn_endless_gate_check(0, rvm_path, &gate) == RVN_ENDLESS_ERR_DISABLED);
    CHECK(gate.active == 0);
    struct rvn_campaign *campaign = allocate(sizeof *campaign);
    struct rvn_persist_snapshot *snap = allocate(sizeof *snap);
    struct rvn_combatant actors[2];
    struct rvn_endless_combat_mods mods = {0};
    mods.affix_totals[RVN_AFFIX_COMBO3_SPELL_PROC] = 100;
    mods.affix_totals[RVN_AFFIX_PERFECT_BLOCK_COUNTER] = 100;
    mods.affix_totals[RVN_AFFIX_TALISMAN_MASTERY] = 10;
    rvn_campaign_init(campaign, "Ahkuilon", UINT64_C(0xcafe));
    rvn_persist_snapshot_init(snap);
    actors[0] = campaign->hero;
    rvn_combatant_init(&actors[1], &campaign->combat_rules, &campaign->chars,
                       "Sparring partner", 1, 0);
    (void)rvn_combat_start_attack(&actors[0], &campaign->chars, 0, 0);
    for (int i = 0; i < 12; ++i) {
        CHECK(rvn_campaign_step(campaign, 1, i % 2, 0) == RVN_CAMPAIGN_OK);
        rvn_combat_step(actors, 2, &campaign->combat_rules, &campaign->chars,
                        &campaign->rng, 0);
        rvn_endless_combat_on_hit(gate.active, &mods, &actors[0], &actors[1],
                                  3, 1, 100, &campaign->rng, NULL);
        rvn_endless_combat_on_block(gate.active, &mods, &actors[0], &actors[1],
                                    1, &campaign->rng, NULL);
        rvn_endless_combat_on_spell(gate.active, &mods, &actors[0],
                                    &campaign->sheet, 100, &campaign->rng,
                                    NULL, NULL);
    }
    struct vanilla_result result = {0};
    result.campaign = rvn_campaign_digest(campaign);
    result.combat = rvn_combat_digest(actors, 2);
    CHECK(rvn_campaign_to_snapshot(campaign, snap) == RVN_CAMPAIGN_OK);
    CHECK(rvn_persist_snapshot_encode(snap, &result.snapshot.bytes,
                                      &result.snapshot.len) == RVN_PERSIST_OK);
    rvn_persist_snapshot_free(snap);
    rvn_campaign_free(campaign);
    free(snap);
    free(campaign);
    return result;
}

static uint64_t test_gate_and_vanilla_zero_drift(const char *tmp_dir)
{
    char *path = join_path(tmp_dir, "Endless.rvm");
    struct rvn_endless_gate_result gate;
    CHECK(rvn_endless_gate_check(1, path, &gate) == RVN_ENDLESS_ERR_MODULE_MISSING);
    CHECK(gate.active == 0);
    struct vanilla_result absent = run_vanilla(path);

    write_stored_zip(path, "readme.txt", "Missing the ruleset");
    CHECK(rvn_endless_gate_check(1, path, &gate) == RVN_ENDLESS_ERR_FORMAT);
    CHECK(gate.active == 0);
    write_stored_zip(path, "endless.def", rvn_endless_default_loot_def());
    flip_byte(path, 30u + sizeof "endless.def" - 1u);
    CHECK(rvn_endless_gate_check(1, path, &gate) == RVN_ENDLESS_ERR_FORMAT);
    CHECK(gate.active == 0);
    write_stored_zip(path, "endless.def", rvn_endless_default_loot_def());
    CHECK(rvn_endless_gate_check(0, path, &gate) == RVN_ENDLESS_ERR_DISABLED);
    CHECK(gate.active == 0);
    CHECK(rvn_endless_gate_check(1, path, &gate) == RVN_ENDLESS_OK);
    CHECK(gate.active == 1);
    char *link_path = join_path(tmp_dir, "Endless_link.rvm");
    CHECK(symlink("Endless.rvm", link_path) == 0);
    CHECK(rvn_endless_gate_check(1, link_path, &gate) == RVN_ENDLESS_ERR_FORMAT);
    CHECK(unlink(link_path) == 0);
    free(link_path);

    struct vanilla_result present = run_vanilla(path);
    CHECK(absent.campaign == present.campaign);
    CHECK(absent.combat == present.combat);
    CHECK(absent.snapshot.len == present.snapshot.len);
    CHECK(memcmp(absent.snapshot.bytes, present.snapshot.bytes,
                 absent.snapshot.len) == 0);

    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_u64(&hash, absent.campaign);
    rvn_hash_u64(&hash, absent.combat);
    rvn_hash_bytes(&hash, absent.snapshot.bytes, absent.snapshot.len);
    free(present.snapshot.bytes);
    free(absent.snapshot.bytes);
    free(path);
    return rvn_hash_digest(&hash);
}

static void verify_manifest(const struct rvn_endless_manifest *expected,
                            const struct rvn_endless_manifest *actual,
                            enum rvn_endless_err status)
{
    char diag[RVN_ENDLESS_DIAG_CAP] = {0};
    CHECK(rvn_endless_manifest_verify(expected, actual, diag, sizeof diag) == status);
    if (status != RVN_ENDLESS_OK) CHECK(diag[0] != '\0');
}

static struct rvn_endless_manifest *test_manifest_diagnostics(const char *rvm_path)
{
    struct rvn_vfs vfs;
    rvn_vfs_init(&vfs);
    CHECK(rvn_vfs_mount_zip(&vfs, rvm_path) == RVN_VFS_OK);
    struct rvn_endless_manifest *expected = allocate(sizeof *expected);
    struct rvn_endless_manifest *actual = allocate(sizeof *actual);
    rvn_endless_manifest_init(expected);
    CHECK(rvn_endless_manifest_add_vfs_file(expected, RVN_EMAN_DEF_PACK,
                                           &vfs, "endless.def") == RVN_ENDLESS_OK);
    CHECK(rvn_endless_manifest_add(expected, RVN_EMAN_BASE_MANIFEST,
                                   "base", 17, 8) == RVN_ENDLESS_OK);
    rvn_vfs_destroy(&vfs);

    *actual = *expected;
    verify_manifest(expected, actual, RVN_ENDLESS_OK);
    ++actual->sim_compat_version;
    verify_manifest(expected, actual, RVN_ENDLESS_ERR_VERSION_MISMATCH);
    *actual = *expected;
    actual->entries[0].hash ^= 1u;
    verify_manifest(expected, actual, RVN_ENDLESS_ERR_MANIFEST_MISMATCH);
    *actual = *expected;
    actual->entries[0] = expected->entries[1];
    actual->entries[1] = expected->entries[0];
    verify_manifest(expected, actual, RVN_ENDLESS_ERR_MANIFEST_REORDERED);
    *actual = *expected;
    --actual->count;
    verify_manifest(expected, actual, RVN_ENDLESS_ERR_MANIFEST_MISSING);
    *actual = *expected;
    CHECK(rvn_endless_manifest_add(actual, RVN_EMAN_TEMPLATE_POOL,
                                   "templates", 23, 16) == RVN_ENDLESS_OK);
    verify_manifest(expected, actual, RVN_ENDLESS_ERR_MANIFEST_EXTRA);
    free(actual);
    return expected;
}

static int chr_suffix(const char *name)
{
    size_t len = strlen(name);
    if (len < 4) return 0;
    const char *suffix = name + len - 4;
    return suffix[0] == '.' &&
           (suffix[1] == 'c' || suffix[1] == 'C') &&
           (suffix[2] == 'h' || suffix[2] == 'H') &&
           (suffix[3] == 'r' || suffix[3] == 'R');
}

static char *find_owner_chr(const char *dir, unsigned levels)
{
    DIR *stream = opendir(dir);
    if (!stream) return NULL;
    char *found = NULL;
    const struct dirent *entry;
    while (!found && (entry = readdir(stream)) != NULL) {
        if (is_dot_entry(entry->d_name)) continue;
        char *path = join_path(dir, entry->d_name);
        struct stat st;
        if (lstat(path, &st) == 0) {
            if (S_ISREG(st.st_mode) && chr_suffix(entry->d_name)) {
                found = path;
                break;
            }
            if (levels > 1 && S_ISDIR(st.st_mode))
                found = find_owner_chr(path, levels - 1);
        }
        free(path);
    }
    CHECK(closedir(stream) == 0);
    return found;
}

static uint64_t raw_digest(const struct raw_file *raw)
{
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_bytes(&hash, raw->bytes, raw->len);
    return rvn_hash_digest(&hash);
}

static void test_owner_chr(const char *dir, struct rvn_endless_char *ch)
{
    char *path = find_owner_chr(dir, 2);
    if (!path) return;
    struct raw_file before = read_raw_file(path);
    uint64_t digest = raw_digest(&before);
    struct rvn_chr chr;
    rvn_chr_init(&chr);
    if (rvn_chr_parse(before.bytes, before.len, &chr) == RVN_SAVE_OK) {
        CHECK(rvn_endless_char_import_vanilla_chr(&chr, 11u, ch) == RVN_ENDLESS_OK);
        CHECK(ch->is_hardcore == 0);
        CHECK(ch->unlocked_tier == RVN_ENDLESS_TIER_NORMAL);
        CHECK(ch->source_chr_hash != 0);
    }
    CHECK(raw_digest(&before) == digest);
    struct raw_file after = read_raw_file(path);
    CHECK(after.len == before.len && raw_digest(&after) == digest);
    rvn_chr_free(&chr);
    free(after.bytes);
    free(before.bytes);
    free(path);
}

static void test_vanilla_chr_import(void)
{
    struct rvn_chr chr;
    rvn_chr_init(&chr);
    chr.version = RVN_SAVE_VERSION;
    chr.hdr_u16[2] = 0x83u;
    memcpy(chr.name, "TestHero", sizeof "TestHero");
    chr.name_len = 8;
    chr.body_size = chr.primary_size = 20u + chr.name_len;

    struct raw_file raw = {0};
    CHECK(rvn_chr_write(&chr, &raw.bytes, &raw.len) == RVN_SAVE_OK);
    CHECK(rvn_chr_parse(raw.bytes, raw.len, &chr) == RVN_SAVE_OK);
    struct rvn_endless_char *ch = allocate(sizeof *ch);
    CHECK(rvn_endless_char_import_vanilla_chr(&chr, 11u, ch) == RVN_ENDLESS_OK);
    CHECK(ch->is_hardcore == 0 && ch->hc_dead == 0);
    CHECK(ch->unlocked_tier == RVN_ENDLESS_TIER_NORMAL);
    CHECK(ch->archetype == RVN_ARCH_LOCKE);
    CHECK(ch->source_chr_hash == rvn_chr_hash(&chr));
    rvn_chr_free(&chr);
    free(raw.bytes);

    const char *owner_dir = getenv("RVN_OWNER_DIR");
    if (owner_dir && *owner_dir) test_owner_chr(owner_dir, ch);

    struct rvn_endless_char *hc = allocate(sizeof *hc);
    rvn_endless_char_create(hc, 22u, "IronHC", RVN_ARCH_NAVARRO, 1);
    CHECK(hc->is_hardcore == 1 && hc->level == 1);
    CHECK(hc->unlocked_tier == RVN_ENDLESS_TIER_NORMAL);
    free(hc);
    free(ch);
}

static void test_strict_loot_filtering(void)
{
    static const char loot_def[] =
        "AFFIX \"Honed\" BEGIN\nid 1\nkind flat_damage\nsuffix 0\n"
        "min_ilvl 1\nmax_ilvl 99\nweight 1\nslot_mask 1\nmin_val 1\nmax_val 2\nEND\n"
        "AFFIX \"Reinforced\" BEGIN\nid 2\nkind armor_prot\nsuffix 0\n"
        "min_ilvl 1\nmax_ilvl 99\nweight 1\nslot_mask 2\nmin_val 1\nmax_val 2\nEND\n"
        "AFFIX \"of Fortune\" BEGIN\nid 3\nkind magic_find\nsuffix 1\n"
        "min_ilvl 50\nmax_ilvl 99\nweight 1\nslot_mask 1\nmin_val 1\nmax_val 2\nEND\n"
        "UNIQUE \"Blade\" BEGIN\nid 1\nbase_class weapon\nbase_type 9101\n"
        "min_ilvl 50\nweight 1\nsockets 0\naffix flat_damage 5\nEND\n"
        "UNIQUE \"Mantle\" BEGIN\nid 2\nbase_class armor\nbase_type 9102\n"
        "min_ilvl 1\nweight 1\nsockets 0\naffix armor_prot 5\nEND\n";
    struct rvn_endless_loot_db db;
    struct rvn_endless_item item;
    struct rvn_rng rng;
    rvn_endless_loot_db_init(&db);
    CHECK(rvn_endless_loot_db_load_buf(&db, (const uint8_t *)loot_def,
                                      sizeof loot_def - 1) == RVN_ENDLESS_OK);
    rvn_rng_seed(&rng, 0x12345678u);
    CHECK(rvn_endless_roll_item(&db, &rng, 9101u, RVN_EBASE_WEAPON,
                               10, 0, RVN_RARITY_MAGIC, &item) == RVN_ENDLESS_OK);
    CHECK(item.affix_count == 1 && item.affixes[0].affix_id == 1);
    CHECK(rvn_endless_roll_item(&db, &rng, 9101u, RVN_EBASE_WEAPON,
                               10, 0, RVN_RARITY_RARE, &item) == RVN_ENDLESS_ERR_RECIPE);
    CHECK(rvn_endless_roll_item(&db, &rng, 9103u, RVN_EBASE_JEWELRY,
                               10, 0, RVN_RARITY_MAGIC, &item) == RVN_ENDLESS_ERR_RECIPE);
    CHECK(rvn_endless_roll_item(&db, &rng, 9101u, RVN_EBASE_WEAPON,
                               10, 0, RVN_RARITY_UNIQUE, &item) == RVN_ENDLESS_ERR_RECIPE);
    CHECK(rvn_endless_roll_item(&db, &rng, 9101u, RVN_EBASE_WEAPON,
                               50, 0, RVN_RARITY_UNIQUE, &item) == RVN_ENDLESS_OK);
    CHECK(item.unique_id == 1);
    rvn_endless_loot_db_free(&db);

    rvn_endless_loot_db_init(&db);
    const char *default_def = rvn_endless_default_loot_def();
    CHECK(rvn_endless_loot_db_load_buf(&db, (const uint8_t *)default_def,
                                      strlen(default_def)) == RVN_ENDLESS_OK);
    for (size_t i = 0; i < 64; ++i)
        CHECK(rvn_endless_roll_item(&db, &rng, 9104u, RVN_EBASE_CHARM,
                                   10, 0, -1, &item) == RVN_ENDLESS_OK);
    rvn_endless_loot_db_free(&db);
}

static uint64_t test_item_rolls(const struct rvn_endless_loot_db *db)
{
    struct rvn_endless_item item, repeat;
    uint64_t rare_digest = 0;
    for (int rarity = RVN_RARITY_NORMAL; rarity <= RVN_RARITY_UNIQUE; ++rarity) {
        struct rvn_rng rng, replay;
        rvn_rng_seed(&rng, 0x12345678u);
        rvn_rng_seed(&replay, 0x12345678u);
        CHECK(rvn_endless_roll_item(db, &rng, 9002u, RVN_EBASE_WEAPON,
                                    30, 0, rarity, &item) == RVN_ENDLESS_OK);
        CHECK(rvn_endless_roll_item(db, &replay, 9002u, RVN_EBASE_WEAPON,
                                    30, 0, rarity, &repeat) == RVN_ENDLESS_OK);
        CHECK(item.rarity == rarity);
        uint64_t digest = rvn_endless_item_digest(&item);
        CHECK(digest == rvn_endless_item_digest(&repeat));
        switch (rarity) {
        case RVN_RARITY_NORMAL:
            CHECK(item.affix_count == 0);
            break;
        case RVN_RARITY_MAGIC:
            CHECK(item.affix_count >= 1 && item.affix_count <= 2);
            break;
        case RVN_RARITY_RARE:
            CHECK(item.affix_count >= 3 && item.affix_count <= 6);
            rare_digest = digest;
            break;
        case RVN_RARITY_SET:
            CHECK(item.set_id > 0);
            break;
        case RVN_RARITY_UNIQUE:
            CHECK(item.unique_id > 0);
            break;
        }
    }
    return rare_digest;
}

static void test_set_bonuses(const struct rvn_endless_loot_db *db)
{
    CHECK(db->set_count == 5);
    struct rvn_endless_item *gear = allocate(3 * sizeof *gear);
    const uint8_t valid[] = {1, 1, 1};
    for (uint16_t id = 1; id <= 5; ++id) {
        for (size_t i = 0; i < sizeof valid; ++i) {
            gear[i].base_type_id = (uint32_t)i + 1;
            gear[i].rarity = RVN_RARITY_SET;
            gear[i].set_id = id;
        }
        struct rvn_endless_combat_mods mods;
        rvn_endless_gear_summary(gear, valid, 2, db, &mods);
        CHECK(mods.active_set_bonuses == 1);
        rvn_endless_gear_summary(gear, valid, 3, db, &mods);
        CHECK(mods.active_set_bonuses == 2);
    }
    free(gear);
}

static void hash_proc(struct rvn_hash *hash,
                      const struct rvn_endless_proc_event *event)
{
    rvn_hash_u32(hash, event->flags);
    rvn_hash_u32(hash, (uint32_t)event->bonus_dmg);
    rvn_hash_u32(hash, (uint32_t)event->aoe_dmg);
    rvn_hash_u32(hash, (uint32_t)event->leech_hp);
    rvn_hash_u32(hash, (uint32_t)event->mana_restored);
    rvn_hash_u32(hash, (uint32_t)event->counter_dmg);
    rvn_hash_u32(hash, (uint32_t)event->cooldown_saved);
    rvn_hash_bytes(hash, &event->free_charge, 1);
}

static void check_empty_proc(const struct rvn_endless_proc_event *event)
{
    CHECK(event->flags == 0 && event->bonus_dmg == 0 && event->aoe_dmg == 0);
    CHECK(event->leech_hp == 0 && event->mana_restored == 0 && event->counter_dmg == 0);
    CHECK(event->cooldown_saved == 0 && event->free_charge == 0);
}

static void test_hit_and_block(const struct rvn_endless_combat_mods *mods,
                               struct rvn_rng *rng, struct rvn_hash *hash)
{
    struct rvn_combatant attacker = {.hp = 50, .max_hp = 100};
    struct rvn_combatant defender = {.hp = 100, .max_hp = 100,
                                     .mana = 5, .max_mana = 30};
    struct rvn_endless_proc_event event = {.flags = UINT32_MAX};
    rvn_endless_combat_on_hit(0, mods, &attacker, &defender, 3, 1, 100, rng, &event);
    check_empty_proc(&event);
    CHECK(attacker.hp == 50 && defender.hp == 100);

    rvn_endless_combat_on_hit(1, mods, &attacker, &defender, 3, 1, 100, rng, &event);
    CHECK(event.flags == (RVN_EPROC_FINISHER_AOE | RVN_EPROC_FINISHER_LEECH |
                          RVN_EPROC_FINISHER_NOVA | RVN_EPROC_COMBO3_SPELL));
    CHECK(event.aoe_dmg > 0 && event.leech_hp > 0);
    CHECK(attacker.hp > 50 && defender.hp < 100);
    hash_proc(hash, &event);

    int32_t attacker_hp = attacker.hp;
    rvn_endless_combat_on_block(0, mods, &defender, &attacker, 1, rng, &event);
    check_empty_proc(&event);
    CHECK(defender.mana == 5 && attacker.hp == attacker_hp);

    rvn_endless_combat_on_block(1, mods, &defender, &attacker, 1, rng, &event);
    CHECK(event.flags == (RVN_EPROC_BLOCK_MANA | RVN_EPROC_BLOCK_COUNTER));
    CHECK(event.mana_restored > 0 && event.counter_dmg > 0);
    CHECK(defender.mana == 5 + event.mana_restored);
    CHECK(attacker.hp == attacker_hp - event.counter_dmg);
    hash_proc(hash, &event);
}

static void test_spell_procs(const struct rvn_endless_combat_mods *mods,
                             struct rvn_rng *rng, struct rvn_hash *hash)
{
    struct rvn_combatant caster = {0};
    struct rvn_char_sheet sheet = {.spell_cooldown = 20};
    struct rvn_endless_proc_event event = {.flags = UINT32_MAX};
    int32_t scaled = 0;
    rvn_endless_combat_on_spell(0, mods, &caster, &sheet, 100, rng, &scaled, &event);
    check_empty_proc(&event);
    CHECK(scaled == 100 && sheet.spell_cooldown == 20);

    rvn_endless_combat_on_spell(1, mods, &caster, &sheet, 100, rng, &scaled, &event);
    CHECK(event.flags == (RVN_EPROC_SPELL_WEAVE | RVN_EPROC_FREE_TALISMAN));
    CHECK(scaled > 100 && sheet.spell_cooldown < 20);
    CHECK(event.cooldown_saved > 0 && event.free_charge == 1);
    hash_proc(hash, &event);
    rvn_hash_u32(hash, (uint32_t)scaled);
}

static uint64_t test_combat_procs(const struct rvn_endless_loot_db *db)
{
    static const struct rvn_endless_affix_val affixes[] = {
        {.kind = RVN_AFFIX_FINISHER_AOE_PCT, .value = 20},
        {.kind = RVN_AFFIX_FINISHER_LEECH_PCT, .value = 10},
        {.kind = RVN_AFFIX_FINISHER_NOVA_DMG, .value = 15},
        {.kind = RVN_AFFIX_PERFECT_BLOCK_MANA, .value = 8},
        {.kind = RVN_AFFIX_PERFECT_BLOCK_COUNTER, .value = 12},
        {.kind = RVN_AFFIX_COMBO3_SPELL_PROC, .value = 10},
        {.kind = RVN_AFFIX_TALISMAN_MASTERY, .value = 18},
        {.kind = RVN_AFFIX_SPELL_WEAVE_RECOVERY, .value = 5},
        {.kind = RVN_AFFIX_FREE_TALISMAN_CHARGE, .value = 10},
        {.kind = RVN_AFFIX_FLAT_DAMAGE, .value = 6},
        {.kind = RVN_AFFIX_LIFE_ON_HIT, .value = 3}
    };
    const uint8_t valid[] = {1, 1};
    struct rvn_endless_item *gear = allocate(sizeof valid * sizeof *gear);
    for (size_t i = 0; i < sizeof affixes / sizeof affixes[0]; ++i) {
        struct rvn_endless_item *item = &gear[i / RVN_ENDLESS_MAX_AFFIXES_PER_ITEM];
        item->affixes[item->affix_count++] = affixes[i];
    }
    struct rvn_endless_combat_mods mods;
    rvn_endless_gear_summary(gear, valid, sizeof valid, db, &mods);
    free(gear);

    struct rvn_hash hash;
    rvn_hash_init(&hash);
    for (size_t i = 0; i < RVN_AFFIX_COUNT; ++i)
        rvn_hash_u32(&hash, (uint32_t)mods.affix_totals[i]);
    rvn_hash_u32(&hash, mods.active_set_bonuses);
    rvn_hash_u32(&hash, mods.active_talisman_words);
    struct rvn_rng rng;
    rvn_rng_seed(&rng, 0x12345678u);
    test_hit_and_block(&mods, &rng, &hash);
    test_spell_procs(&mods, &rng, &hash);
    return rvn_hash_digest(&hash);
}

static void test_rarity_overlays(void)
{
    uint8_t *rgba = allocate(8 * 8 * 4);
    memset(rgba, 255, 8 * 8 * 4);
    struct rvn_world_sprite sprite = {.w = 8, .h = 8, .rgba = rgba};
    struct rvn_scene scene;
    struct rvn_frame frame;
    CHECK(rvn_scene_init(&scene, 64, 64, RVN_SCENE_PATTERN_WORLD) == 0);
    CHECK(rvn_frame_alloc(&frame, 64, 64) == 0);
    CHECK(rvn_world_view_prepare(NULL, NULL, NULL, 0) == 0);
    scene.world.sprites = &sprite;
    scene.world.sprite_count = 1;

    uint64_t digests[RVN_RARITY_UNIQUE + 1] = {0};
    for (int rarity = RVN_RARITY_NORMAL; rarity <= RVN_RARITY_UNIQUE; ++rarity) {
        rvn_endless_apply_rarity_overlay((enum rvn_endless_rarity)rarity, &sprite);
        CHECK(rvn_world_sprites_prepare(&sprite, scene.world.sprite_count) == 0);
        CHECK(rvn_scene_compose(&scene, &frame) == 0);
        digests[rarity] = rvn_frame_hash(&frame);
        CHECK(digests[rarity] != 0);
        for (int prior = RVN_RARITY_NORMAL; prior < rarity; ++prior)
            CHECK(digests[rarity] != digests[prior]);
    }
    rvn_frame_free(&frame);
    free(rgba);
}

static uint64_t test_itemization_combat_and_overlays(
    const struct rvn_endless_loot_db *db, uint64_t *out_mods_digest)
{
    uint64_t rare_digest = test_item_rolls(db);
    test_set_bonuses(db);
    *out_mods_digest = test_combat_procs(db);
    test_rarity_overlays();
    return rare_digest;
}

static void test_talisman_words(const struct rvn_endless_loot_db *db)
{
    struct rvn_endless_item *talismans = allocate(4 * sizeof *talismans);
    struct rvn_endless_item *e1 = &talismans[0], *e2 = &talismans[1];
    struct rvn_endless_item *s2 = &talismans[2], *u2 = &talismans[3];
    CHECK(rvn_endless_make_talisman(RVN_TSYM_EMBER, RVN_TALISMAN_CRACKED, e1)
          == RVN_ENDLESS_OK);
    CHECK(rvn_endless_make_talisman(RVN_TSYM_EMBER, RVN_TALISMAN_PURE, e2)
          == RVN_ENDLESS_OK);
    CHECK(rvn_endless_make_talisman(RVN_TSYM_SOUL, RVN_TALISMAN_PURE, s2)
          == RVN_ENDLESS_OK);
    CHECK(rvn_endless_make_talisman(RVN_TSYM_SUN, RVN_TALISMAN_PURE, u2)
          == RVN_ENDLESS_OK);

    const struct {
        uint8_t base_class, rarity;
        const struct rvn_endless_item *sequence[3];
        uint16_t word_id;
    } cases[] = {
        {RVN_EBASE_WEAPON, RVN_RARITY_NORMAL, {e2, s2, u2}, 2},
        {RVN_EBASE_WEAPON, RVN_RARITY_NORMAL, {s2, e2, u2}, 0},
        {RVN_EBASE_ARMOR, RVN_RARITY_NORMAL, {e2, s2, u2}, 0},
        {RVN_EBASE_WEAPON, RVN_RARITY_RARE, {e2, s2, u2}, 0},
        {RVN_EBASE_WEAPON, RVN_RARITY_NORMAL, {e1, s2, u2}, 0},
    };
    struct rvn_endless_item *base = allocate(sizeof *base);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        *base = (struct rvn_endless_item){
            .base_class = cases[i].base_class, .rarity = cases[i].rarity,
            .socket_count = 3,
        };
        for (size_t j = 0; j < 3; ++j)
            CHECK(rvn_endless_socket_insert(base, cases[i].sequence[j], db)
                  == RVN_ENDLESS_OK);
        CHECK(base->talisman_word_id == cases[i].word_id);
        if (cases[i].word_id) {
            CHECK(strcmp(base->name, "Soulfire Brand") == 0);
            CHECK(rvn_endless_socket_insert(base, e2, db) == RVN_ENDLESS_ERR_NO_SPACE);
            const uint8_t equipped = 1;
            struct rvn_endless_combat_mods mods;
            rvn_endless_gear_summary(base, &equipped, 1, db, &mods);
            CHECK(mods.active_talisman_words == 1);
            CHECK(mods.affix_totals[RVN_AFFIX_FLAT_DAMAGE] == 35 + 4 + 4);
            CHECK(mods.affix_totals[RVN_AFFIX_FINISHER_NOVA_DMG] == 45);
            CHECK(mods.affix_totals[RVN_AFFIX_LIFE_ON_HIT] == 8);
        }
    }
    free(base);
    free(talismans);
}

static void check_altar_abort(struct rvn_endless_char *ch,
                              struct rvn_endless_char *before,
                              const struct rvn_endless_loot_db *db,
                              const struct rvn_endless_altar_req *req,
                              int is_ranked, struct rvn_rng *rng,
                              enum rvn_endless_err expected)
{
    memcpy(before, ch, sizeof *ch);
    const struct rvn_rng rng_before = *rng;
    CHECK(rvn_endless_altar_transmute(ch, db, req, is_ranked, rng, NULL) == expected);
    CHECK(memcmp(ch, before, sizeof *ch) == 0);
    CHECK(rng->state == rng_before.state);
}

static void test_altar(const struct rvn_endless_loot_db *db)
{
    struct rvn_endless_char *ch = allocate(sizeof *ch);
    struct rvn_endless_char *before = allocate(sizeof *before);
    rvn_endless_char_create(ch, 33u, "AltarHero", RVN_ARCH_LOCKE, 0);
    ch->gold = 5000;
    struct rvn_rng rng;
    rvn_rng_seed(&rng, 0x12345678u);

    ch->bag_count = 3;
    for (uint32_t i = 0; i < ch->bag_count; ++i)
        CHECK(rvn_endless_make_talisman(RVN_TSYM_EMBER, RVN_TALISMAN_CRACKED,
                                      &ch->bag[i]) == RVN_ENDLESS_OK);
    struct rvn_endless_altar_req req = {
        .op = RVN_ALTAR_UPGRADE_TALISMAN, .bag_idx = {0, 1, 2}, .idx_count = 3,
    };
    uint32_t result;
    CHECK(rvn_endless_altar_transmute(ch, db, &req, 0, &rng, &result) == RVN_ENDLESS_OK);
    CHECK(ch->bag_count == 1 && result == 0 && ch->gold == 4900);
    CHECK(ch->bag[result].base_class == RVN_EBASE_TALISMAN);
    CHECK(ch->bag[result].talisman_sym == RVN_TSYM_EMBER);
    CHECK(ch->bag[result].talisman_tier == RVN_TALISMAN_PURE);

    const uint32_t base_idx = ch->bag_count;
    const uint32_t material_idx = base_idx + 1;
    ch->bag[base_idx] = (struct rvn_endless_item){
        .base_type_id = 9002u, .base_class = RVN_EBASE_WEAPON,
        .rarity = RVN_RARITY_NORMAL, .ilvl = 30, .socket_count = 1,
    };
    CHECK(rvn_endless_make_talisman(RVN_TSYM_WARD, RVN_TALISMAN_ANCIENT,
                                  &ch->bag[material_idx]) == RVN_ENDLESS_OK);
    ch->bag_count = material_idx + 1;
    req = (struct rvn_endless_altar_req){
        .op = RVN_ALTAR_PUNCH_SOCKET, .bag_idx = {base_idx, material_idx}, .idx_count = 2,
    };
    CHECK(rvn_endless_altar_transmute(ch, db, &req, 0, &rng, &result) == RVN_ENDLESS_OK);
    CHECK(ch->bag_count == material_idx && result == base_idx);
    CHECK(ch->bag[result].socket_count == 2);

    ch->bag[base_idx].rarity = RVN_RARITY_RARE;
    CHECK(rvn_endless_make_talisman(RVN_TSYM_FROST, RVN_TALISMAN_PURE,
                                  &ch->bag[material_idx]) == RVN_ENDLESS_OK);
    ch->bag_count = material_idx + 1;
    req.op = RVN_ALTAR_REROLL_RARE;
    CHECK(rvn_endless_altar_transmute(ch, db, &req, 0, &rng, &result) == RVN_ENDLESS_OK);
    CHECK(ch->bag_count == material_idx && result == base_idx);
    CHECK(ch->bag[result].affix_count >= 3);

    const struct rvn_endless_item armor_base = {
        .base_type_id = 9003u, .base_class = RVN_EBASE_ARMOR,
        .rarity = RVN_RARITY_NORMAL, .ilvl = 30,
    };
    ch->bag[base_idx] = armor_base;
    CHECK(rvn_endless_make_talisman(RVN_TSYM_WARD, RVN_TALISMAN_CRACKED,
                                  &ch->bag[material_idx]) == RVN_ENDLESS_OK);
    ch->bag_count = material_idx + 1;
    req.op = RVN_ALTAR_TARGETED_CRAFT;
    req.target_archetype = RVN_ARCH_NAVARRO;
    CHECK(rvn_endless_altar_transmute(ch, db, &req, 0, &rng, &result) == RVN_ENDLESS_OK);
    CHECK(ch->bag_count == material_idx && result == base_idx);
    CHECK(ch->bag[result].rarity == RVN_RARITY_RARE);
    int has_counter = 0;
    for (size_t i = 0; i < ch->bag[result].affix_count; ++i)
        if (ch->bag[result].affixes[i].kind == RVN_AFFIX_PERFECT_BLOCK_COUNTER)
            has_counter = 1;
    CHECK(has_counter);

    ch->bag[base_idx] = armor_base;
    CHECK(rvn_endless_make_talisman(RVN_TSYM_WARD, RVN_TALISMAN_CRACKED,
                                  &ch->bag[material_idx]) == RVN_ENDLESS_OK);
    ch->bag_count = material_idx + 1;
    req.target_archetype = RVN_ARCH_LOCKE;
    CHECK(rvn_endless_altar_transmute(ch, db, &req, 0, &rng, &result) == RVN_ENDLESS_OK);
    CHECK(ch->bag_count == material_idx && result == base_idx);
    CHECK(ch->bag[result].base_class == RVN_EBASE_ARMOR);
    CHECK(ch->bag[result].rarity == RVN_RARITY_RARE);
    CHECK(ch->bag[result].affix_count >= 3);
    for (size_t i = 0; i < ch->bag[result].affix_count; ++i)
        CHECK(ch->bag[result].affixes[i].kind != RVN_AFFIX_FINISHER_AOE_PCT);
    req.target_archetype = RVN_ARCH_NAVARRO;

    CHECK(rvn_endless_make_talisman(RVN_TSYM_WARD, RVN_TALISMAN_CRACKED,
                                  &ch->bag[material_idx]) == RVN_ENDLESS_OK);
    ch->bag_count = material_idx + 1;
    const uint32_t gold = ch->gold;
    ch->gold = 0;
    check_altar_abort(ch, before, db, &req, 0, &rng, RVN_ENDLESS_ERR_COST);
    ch->gold = gold;

    req.bag_idx[0] = req.bag_idx[1] = 0;
    check_altar_abort(ch, before, db, &req, 0, &rng, RVN_ENDLESS_ERR_ARG);
    req.bag_idx[0] = base_idx;
    req.bag_idx[1] = material_idx;
    req.op = RVN_ALTAR_PUNCH_SOCKET;
    check_altar_abort(ch, before, db, &req, 0, &rng, RVN_ENDLESS_ERR_RECIPE);
    req.op = RVN_ALTAR_TARGETED_CRAFT;
    req.use_shared_stash = 1;
    check_altar_abort(ch, before, db, &req, 1, &rng, RVN_ENDLESS_ERR_RANKED_FORBIDDEN);

    free(before);
    free(ch);
}

static char *endless_char_path(const char *tmp_dir, uint64_t char_id)
{
    size_t cap = strlen(tmp_dir) + sizeof "/endless/endless_chr/0000000000000000.echr";
    char *path = allocate(cap);
    int n = snprintf(path, cap, "%s/endless/endless_chr/%016" PRIx64 ".echr",
                     tmp_dir, char_id);
    CHECK(n >= 0 && (size_t)n < cap);
    return path;
}

static void test_stash_and_claim_ledgers(const char *tmp_dir,
                                         const struct rvn_endless_manifest *manifest)
{
    struct rvn_endless_char *ch_a = allocate(sizeof *ch_a);
    struct rvn_endless_char *ch_b = allocate(sizeof *ch_b);
    struct rvn_endless_char *ch_hc = allocate(sizeof *ch_hc);
    struct rvn_endless_stash *sc_stash = allocate(sizeof *sc_stash);
    struct rvn_endless_stash *hc_stash = allocate(sizeof *hc_stash);
    struct rvn_endless_session *ses = allocate(sizeof *ses);
    struct rvn_endless_session *ses_loaded = allocate(sizeof *ses_loaded);
    rvn_endless_char_create(ch_a, 101u, "StashA", RVN_ARCH_LOCKE, 0);
    rvn_endless_char_create(ch_b, 102u, "StashB", RVN_ARCH_LOCKE, 0);
    rvn_endless_char_create(ch_hc, 201u, "StashHC", RVN_ARCH_LOCKE, 1);
    CHECK(rvn_endless_stash_init(sc_stash, 0) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_stash_init(hc_stash, 1) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_make_talisman(RVN_TSYM_EMBER, RVN_TALISMAN_PURE,
                                  &ch_a->bag[0]) == RVN_ENDLESS_OK);
    ch_hc->bag[0] = ch_a->bag[0];
    ch_a->bag_count = ch_hc->bag_count = 1;
    CHECK(ch_a->last_stash_tx_seq == 0);
    CHECK(rvn_endless_char_save(tmp_dir, ch_a) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_char_save(tmp_dir, ch_b) == RVN_ENDLESS_OK);
    CHECK(sc_stash->stash_tx_seq == 0);
    CHECK(rvn_endless_stash_save(tmp_dir, sc_stash) == RVN_ENDLESS_OK);
    CHECK(sc_stash->stash_tx_seq == 1);

    CHECK(rvn_endless_stash_deposit(tmp_dir, ch_hc, sc_stash, 0, 0)
          == RVN_ENDLESS_ERR_MODE_MISMATCH);
    CHECK(rvn_endless_stash_deposit(tmp_dir, ch_a, sc_stash, 0, 1)
          == RVN_ENDLESS_ERR_RANKED_FORBIDDEN);

    char *path_a = endless_char_path(tmp_dir, 101u);
    char *path_b = endless_char_path(tmp_dir, 102u);
    char *stash_path = join_path(tmp_dir, "endless/endless_stash_sc.estash");
    struct raw_file bak_a = read_raw_file(path_a);
    struct rvn_endless_char *stale_a = allocate(sizeof *stale_a);
    *stale_a = *ch_a;
    CHECK(rvn_endless_stash_deposit(tmp_dir, ch_a, sc_stash, 0, 0) == RVN_ENDLESS_OK);
    CHECK(sc_stash->stash_tx_seq == 2 && ch_a->last_stash_tx_seq == 2);
    CHECK(ch_a->char_claim_seq == 2);
    const uint64_t char_digest = rvn_endless_char_digest(ch_a);

    rvn_endless_session_init(ses, 0x777u, 1u, RVN_ENDLESS_TIER_NORMAL, 0, 0);
    ses->manifest = *manifest;
    ses->players_n = 1;
    ses->active_seat_mask = 1;
    ses->seat_char_ids[0] = 101u;
    CHECK(rvn_endless_session_create(tmp_dir, ses) == RVN_ENDLESS_OK);
    CHECK(ses->world_claim_seq == 0);

    CHECK(stale_a->last_stash_tx_seq == 0);
    CHECK(rvn_endless_char_save(tmp_dir, stale_a) == RVN_ENDLESS_ERR_WORLD_ROLLBACK);
    CHECK(rvn_endless_char_load(tmp_dir, 101u, ch_a) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_char_digest(ch_a) == char_digest);
    CHECK(rvn_endless_session_commit_claim(tmp_dir, ses, stale_a, 1)
          == RVN_ENDLESS_ERR_STALE_STASH_SEQ);
    CHECK(ses->world_claim_seq == 0);
    CHECK(rvn_endless_char_load(tmp_dir, 101u, ch_a) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_char_digest(ch_a) == char_digest);
    char diag[256];
    CHECK(rvn_endless_session_load(tmp_dir, 0x777u, manifest, ses_loaded,
                                   diag, sizeof diag) == RVN_ENDLESS_OK);
    CHECK(ses_loaded->world_claim_seq == 0);
    free(stale_a);

    struct raw_file bak_stash = read_raw_file(stash_path);
    CHECK(rvn_endless_stash_withdraw(tmp_dir, ch_b, sc_stash, 0, 0) == RVN_ENDLESS_OK);
    CHECK(sc_stash->stash_tx_seq == 3 && ch_b->bag_count == 1);

    const uint64_t stash_digest = rvn_endless_stash_digest(sc_stash);
    CHECK(rvn_endless_char_load(tmp_dir, 101u, ch_a) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_char_digest(ch_a) == char_digest);
    CHECK(rvn_endless_stash_load(tmp_dir, 0, sc_stash) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_stash_digest(sc_stash) == stash_digest);

    write_raw_file(path_a, &bak_a);
    CHECK(rvn_endless_char_load(tmp_dir, 101u, ch_a) == RVN_ENDLESS_ERR_WORLD_ROLLBACK);
    write_raw_file(stash_path, &bak_stash);
    CHECK(rvn_endless_stash_load(tmp_dir, 0, sc_stash) == RVN_ENDLESS_ERR_STALE_STASH_SEQ);
    CHECK(rvn_endless_char_save(tmp_dir, ch_b) == RVN_ENDLESS_OK);
    flip_byte(path_b, 12u);
    CHECK(rvn_endless_char_load(tmp_dir, 102u, ch_b) == RVN_ENDLESS_ERR_CHECKSUM);
    CHECK(ch_a->last_stash_tx_seq == 2 && ch_a->char_claim_seq == 2);
    CHECK(rvn_endless_char_save(tmp_dir, ch_a) == RVN_ENDLESS_OK);
    CHECK(ch_a->char_claim_seq == 3);
    struct rvn_endless_char *pre_claim_a = allocate(sizeof *pre_claim_a);
    *pre_claim_a = *ch_a;
    struct raw_file bak_claim0 = read_raw_file(path_a);

    char session_name[sizeof "endless/endless_session/0000000000000000.eses"];
    int n = snprintf(session_name, sizeof session_name,
                     "endless/endless_session/%016" PRIx64 ".eses", ses->session_id);
    CHECK(n >= 0 && (size_t)n < sizeof session_name);
    char *session_path = join_path(tmp_dir, session_name);
    struct raw_file bak_ses0 = read_raw_file(session_path);
    CHECK(rvn_endless_session_commit_claim(tmp_dir, ses, ch_a, 1) == RVN_ENDLESS_OK);
    CHECK(ses->world_claim_seq == 1);
    CHECK(ch_a->char_claim_seq == 4);
    CHECK(rvn_endless_char_save(tmp_dir, pre_claim_a) == RVN_ENDLESS_ERR_WORLD_ROLLBACK);
    write_raw_file(path_a, &bak_claim0);
    CHECK(rvn_endless_char_load(tmp_dir, 101u, pre_claim_a) == RVN_ENDLESS_ERR_WORLD_ROLLBACK);
    CHECK(rvn_endless_char_save(tmp_dir, ch_a) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_session_load(tmp_dir, 0x777u, manifest, ses_loaded,
                                   diag, sizeof diag) == RVN_ENDLESS_OK);
    CHECK(ses_loaded->world_claim_seq == 1);
    CHECK(rvn_endless_session_commit_claim(tmp_dir, ses, ch_a, 1) == RVN_ENDLESS_OK);
    CHECK(ses->world_claim_seq == 2);
    write_raw_file(session_path, &bak_ses0);
    CHECK(rvn_endless_session_load(tmp_dir, 0x777u, manifest, ses_loaded,
                                   diag, sizeof diag) == RVN_ENDLESS_ERR_WORLD_ROLLBACK);

    CHECK(rvn_endless_char_save(tmp_dir, ch_hc) == RVN_ENDLESS_OK);
    char *path_hc = endless_char_path(tmp_dir, 201u);
    struct raw_file bak_hc_alive = read_raw_file(path_hc);
    struct rvn_endless_char *hc_alive = allocate(sizeof *hc_alive);
    *hc_alive = *ch_hc;
    ch_hc->hc_dead = 1;
    CHECK(rvn_endless_char_save(tmp_dir, ch_hc) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_char_save(tmp_dir, hc_alive) == RVN_ENDLESS_ERR_HC_DEAD);
    write_raw_file(path_hc, &bak_hc_alive);
    CHECK(rvn_endless_char_load(tmp_dir, 201u, hc_alive) == RVN_ENDLESS_ERR_HC_DEAD);

    free(hc_alive);
    free(bak_hc_alive.bytes);
    free(path_hc);
    free(pre_claim_a);
    free(bak_claim0.bytes);
    free(bak_ses0.bytes);
    free(bak_stash.bytes);
    free(bak_a.bytes);
    free(session_path);
    free(stash_path);
    free(path_b);
    free(path_a);
    free(ses_loaded);
    free(ses);
    rvn_endless_stash_free(hc_stash);
    rvn_endless_stash_free(sc_stash);
    free(hc_stash);
    free(sc_stash);
    free(ch_hc);
    free(ch_b);
    free(ch_a);
}

static void test_ledger_tamper_and_symlink(const char *tmp_dir)
{
    char *tdir = join_path(tmp_dir, "tamper_test");
    CHECK(mkdir(tdir, 0700) == 0);
    struct rvn_endless_char *ch = allocate(sizeof *ch);
    struct rvn_endless_session *ses = allocate(sizeof *ses);
    struct rvn_endless_stash *stash = allocate(sizeof *stash);

    rvn_endless_char_create(ch, 501u, "Tamper", RVN_ARCH_LOCKE, 0);
    CHECK(rvn_endless_char_save(tdir, ch) == RVN_ENDLESS_OK);
    ch->is_hardcore = 1;
    CHECK(rvn_endless_char_save(tdir, ch) == RVN_ENDLESS_ERR_MODE_MISMATCH);
    ch->is_hardcore = 0;
    CHECK(rvn_endless_char_load(tdir, 501u, ch) == RVN_ENDLESS_OK);
    CHECK(ch->is_hardcore == 0);

    char *ledger_path = join_path(tdir, "endless/ledgers/char_00000000000001f5.ledger");
    CHECK(unlink(ledger_path) == 0);
    free(ledger_path);
    CHECK(rvn_endless_char_load(tdir, 501u, ch) == RVN_ENDLESS_ERR_WORLD_ROLLBACK);
    CHECK(rvn_endless_char_save(tdir, ch) == RVN_ENDLESS_ERR_WORLD_ROLLBACK);

    rvn_endless_char_create(ch, 505u, "SessionSC", RVN_ARCH_LOCKE, 0);
    CHECK(rvn_endless_char_save(tdir, ch) == RVN_ENDLESS_OK);
    rvn_endless_session_init(ses, 0x999u, 1u, RVN_ENDLESS_TIER_NORMAL, 0, 1);
    ses->players_n = 1;
    ses->active_seat_mask = 1;
    ses->seat_char_ids[0] = 505u;
    CHECK(rvn_endless_session_create(tdir, ses) == RVN_ENDLESS_ERR_RANKED_FORBIDDEN);
    CHECK(rvn_endless_session_commit_claim(tdir, ses, NULL, 0)
          == RVN_ENDLESS_ERR_RANKED_FORBIDDEN);
    ses->is_ranked = 0;
    CHECK(rvn_endless_session_create(tdir, ses) == RVN_ENDLESS_OK);
    ledger_path = join_path(tdir, "endless/ledgers/session_0000000000000999.ledger");
    CHECK(unlink(ledger_path) == 0);
    free(ledger_path);
    CHECK(rvn_endless_session_load(tdir, 0x999u, &ses->manifest, ses, NULL, 0)
          == RVN_ENDLESS_ERR_WORLD_ROLLBACK);
    CHECK(rvn_endless_session_create(tdir, ses) == RVN_ENDLESS_ERR_WORLD_ROLLBACK);

    rvn_endless_char_create(ch, 502u, "Symlink", RVN_ARCH_LOCKE, 0);
    CHECK(rvn_endless_char_save(tdir, ch) == RVN_ENDLESS_OK);
    char *char_path = endless_char_path(tdir, 502u);
    char *decoy_path = join_path(tdir, "decoy.bin");
    struct raw_file decoy = read_raw_file(char_path);
    write_raw_file(decoy_path, &decoy);
    CHECK(unlink(char_path) == 0);
    CHECK(symlink("../../decoy.bin", char_path) == 0);
    CHECK(rvn_endless_char_load(tdir, 502u, ch) == RVN_ENDLESS_ERR_IO);
    free(decoy.bytes);
    free(decoy_path);
    free(char_path);

    /* A missing SC stash ledger also blocks subsequent SC character saves. */
    CHECK(rvn_endless_stash_init(stash, 0) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_stash_save(tdir, stash) == RVN_ENDLESS_OK);
    ledger_path = join_path(tdir, "endless/ledgers/stash_sc.ledger");
    CHECK(unlink(ledger_path) == 0);
    free(ledger_path);
    CHECK(rvn_endless_stash_load(tdir, 0, stash) == RVN_ENDLESS_ERR_STALE_STASH_SEQ);
    CHECK(rvn_endless_stash_save(tdir, stash) == RVN_ENDLESS_ERR_STALE_STASH_SEQ);

    rvn_endless_stash_free(stash);
    free(stash);
    free(ses);
    free(ch);
    remove_tmp_dir(tdir);
    free(tdir);

    char *stale_dir = join_path(tmp_dir, "stale_save_test");
    CHECK(mkdir(stale_dir, 0700) == 0);
    struct rvn_endless_stash *st1 = allocate(sizeof *st1);
    struct rvn_endless_stash *st2 = allocate(sizeof *st2);
    CHECK(rvn_endless_stash_init(st1, 0) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_stash_save(stale_dir, st1) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_stash_load(stale_dir, 0, st2) == RVN_ENDLESS_OK);
    CHECK(st1->stash_tx_seq == 1 && st2->stash_tx_seq == 1);
    st1->gold = 10;
    CHECK(rvn_endless_stash_save(stale_dir, st1) == RVN_ENDLESS_OK);
    CHECK(st1->stash_tx_seq == 2);
    st2->gold = 20;
    CHECK(rvn_endless_stash_save(stale_dir, st2) == RVN_ENDLESS_ERR_STALE_STASH_SEQ);
    CHECK(rvn_endless_stash_load(stale_dir, 0, st2) == RVN_ENDLESS_OK);
    CHECK(st2->stash_tx_seq == 2 && st2->gold == 10);
    rvn_endless_stash_free(st2);
    rvn_endless_stash_free(st1);
    free(st2);
    free(st1);

    struct rvn_endless_char *c1 = allocate(sizeof *c1);
    struct rvn_endless_char *c2 = allocate(sizeof *c2);
    rvn_endless_char_create(c1, 503u, "Stale", RVN_ARCH_LOCKE, 0);
    CHECK(rvn_endless_char_save(stale_dir, c1) == RVN_ENDLESS_OK);
    CHECK(c1->char_claim_seq == 1);
    *c2 = *c1;
    c1->gold = 55;
    CHECK(rvn_endless_char_save(stale_dir, c1) == RVN_ENDLESS_OK);
    CHECK(c1->char_claim_seq == 2);
    c2->gold = 99;
    CHECK(rvn_endless_char_save(stale_dir, c2) == RVN_ENDLESS_ERR_WORLD_ROLLBACK);
    CHECK(rvn_endless_char_load(stale_dir, 503u, c2) == RVN_ENDLESS_OK);
    CHECK(c2->char_claim_seq == 2 && c2->gold == 55);
    remove_tmp_dir(stale_dir);
    free(stale_dir);

    char *dirlink_dir = join_path(tmp_dir, "dirlink_test");
    char *outside_dir = join_path(tmp_dir, "dirlink_outside");
    CHECK(mkdir(dirlink_dir, 0700) == 0);
    CHECK(mkdir(outside_dir, 0700) == 0);
    rvn_endless_char_create(c1, 504u, "Dirlink", RVN_ARCH_LOCKE, 0);
    CHECK(rvn_endless_char_save(dirlink_dir, c1) == RVN_ENDLESS_OK);
    char_path = endless_char_path(dirlink_dir, 504u);
    char *chr_dir = join_path(dirlink_dir, "endless/endless_chr");
    CHECK(unlink(char_path) == 0);
    CHECK(rmdir(chr_dir) == 0);
    CHECK(symlink("../../dirlink_outside", chr_dir) == 0);
    CHECK(rvn_endless_char_load(dirlink_dir, 504u, c2) == RVN_ENDLESS_ERR_IO);
    CHECK(rvn_endless_char_save(dirlink_dir, c1) == RVN_ENDLESS_ERR_IO);
    CHECK(unlink(chr_dir) == 0);
    CHECK(rmdir(outside_dir) == 0); /* Also verifies the target stayed empty. */
    remove_tmp_dir(dirlink_dir);
    free(chr_dir);
    free(char_path);
    free(outside_dir);
    free(dirlink_dir);
    free(c2);
    free(c1);
}

static void test_session_claim_validation(const char *tmp_dir,
    const struct rvn_endless_manifest *manifest)
{
    const char session_file[] = "endless/endless_session/0000000000000778.eses";
    char *dir = join_path(tmp_dir, "claim_validation");
    CHECK(mkdir(dir, 0700) == 0);
    char *path = join_path(dir, session_file);
    struct rvn_endless_session *ses = allocate(sizeof *ses);
    struct rvn_endless_session *variant = allocate(sizeof *variant);
    struct rvn_endless_session *loaded = allocate(sizeof *loaded);
    struct rvn_endless_char *participants =
        allocate((RVN_ENDLESS_MAX_SEATS + 1u) * sizeof *participants);
    rvn_endless_session_init(ses, 0x778u, 1u, RVN_ENDLESS_TIER_NORMAL, 1, 0);
    ses->manifest = *manifest;
    ses->players_n = 1;
    ses->active_seat_mask = 1;
    ses->seat_char_ids[0] = 201u;
    rvn_endless_char_create(&participants[0], 201u, "ClaimHC", RVN_ARCH_LOCKE, 1);
    CHECK(rvn_endless_char_save(dir, &participants[0]) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_session_create(dir, ses) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_session_load(dir, ses->session_id, NULL, loaded, NULL, 0)
          == RVN_ENDLESS_ERR_ARG);
    CHECK(rvn_endless_session_load(dir, ses->session_id, manifest, loaded, NULL, 0)
          == RVN_ENDLESS_OK);

    for (size_t i = 1; i <= RVN_ENDLESS_MAX_SEATS; ++i)
        rvn_endless_char_create(&participants[i], 201u + i, "ClaimHC",
                                RVN_ARCH_LOCKE, 1);
    CHECK(rvn_endless_session_commit_claim(dir, ses, participants,
                                          RVN_ENDLESS_MAX_SEATS + 1u)
          == RVN_ENDLESS_ERR_LIMIT);
    participants[1] = participants[0];
    CHECK(rvn_endless_session_commit_claim(dir, ses, participants, 2)
          == RVN_ENDLESS_ERR_ARG);

    struct raw_file original = read_raw_file(path);
    const char *variants[] = {"different_seed", "different_hardcore"};
    for (size_t i = 0; i < sizeof variants / sizeof variants[0]; ++i) {
        char *variant_dir = join_path(tmp_dir, variants[i]);
        CHECK(mkdir(variant_dir, 0700) == 0);
        *variant = *ses;
        if (i == 0) ++variant->world_seed;
        else variant->is_hardcore ^= 1u;
        rvn_endless_char_create(&participants[1], 201u, "ClaimVariant",
                                RVN_ARCH_LOCKE, variant->is_hardcore);
        CHECK(rvn_endless_char_save(variant_dir, &participants[1]) == RVN_ENDLESS_OK);
        CHECK(rvn_endless_session_create(variant_dir, variant) == RVN_ENDLESS_OK);
        CHECK(variant->session_id == ses->session_id &&
              variant->world_claim_seq == ses->world_claim_seq);
        char *variant_path = join_path(variant_dir, session_file);
        struct raw_file replacement = read_raw_file(variant_path);
        write_raw_file(path, &replacement);
        CHECK(rvn_endless_session_load(dir, ses->session_id, manifest, loaded, NULL, 0)
              == RVN_ENDLESS_ERR_WORLD_ROLLBACK);
        /* Commit validates the supplied session against the durable world ledger. */
        CHECK(rvn_endless_session_commit_claim(dir, variant, NULL, 0)
              == RVN_ENDLESS_ERR_WORLD_ROLLBACK);
        free(replacement.bytes);
        free(variant_path);
        free(variant_dir);
    }
    write_raw_file(path, &original);
    free(original.bytes);
    participants[0].hc_dead = 1;
    CHECK(rvn_endless_char_save(dir, &participants[0]) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_session_commit_claim(dir, ses, participants, 1)
          == RVN_ENDLESS_ERR_HC_DEAD);
    CHECK(rvn_endless_session_load(dir, ses->session_id, manifest, loaded, NULL, 0)
          == RVN_ENDLESS_ERR_HC_DEAD);
    CHECK(ses->world_claim_seq == loaded->world_claim_seq);

    free(participants);
    free(loaded);
    free(variant);
    free(ses);
    free(path);
    free(dir);
}

static void journal_write_le(uint8_t **cursor, uint64_t value, size_t width)
{
    for (size_t i = 0; i < width; ++i) {
        *(*cursor)++ = (uint8_t)value;
        value >>= 8;
    }
}

static void journal_write_entry(uint8_t **cursor, uint32_t kind, uint64_t key,
                                const struct raw_file *record)
{
    CHECK(record->len <= UINT32_MAX);
    journal_write_le(cursor, kind, 4);
    journal_write_le(cursor, key, 8);
    journal_write_le(cursor, record->len, 4);
    memcpy(*cursor, record->bytes, record->len);
    *cursor += record->len;
}

static void create_ember_char(const char *dir, struct rvn_endless_char *ch,
                              uint64_t id, uint32_t count)
{
    rvn_endless_char_create(ch, id, "Ember", RVN_ARCH_LOCKE, 0);
    for (uint32_t i = 0; i < count; ++i)
        CHECK(rvn_endless_make_talisman(RVN_TSYM_EMBER, RVN_TALISMAN_PURE,
                                      &ch->bag[i]) == RVN_ENDLESS_OK);
    ch->bag_count = count;
    CHECK(ch->last_stash_tx_seq == 0);
    CHECK(rvn_endless_char_save(dir, ch) == RVN_ENDLESS_OK);
}

static void test_stash_ledger_missing_character(const char *tmp_dir)
{
    const char ledger_file[] = "endless/ledgers/stash_sc.ledger";
    char *dir = join_path(tmp_dir, "stash_live");
    char *older_dir = join_path(tmp_dir, "stash_older");
    CHECK(mkdir(dir, 0700) == 0);
    CHECK(mkdir(older_dir, 0700) == 0);
    struct rvn_endless_char *ch = allocate(sizeof *ch);
    struct rvn_endless_char *other = allocate(sizeof *other);
    struct rvn_endless_char *loaded = allocate(sizeof *loaded);
    struct rvn_endless_stash st = {0}, older_st = {0};
    create_ember_char(older_dir, other, 332u, 1);
    CHECK(rvn_endless_stash_init(&older_st, 0) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_stash_save(older_dir, &older_st) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_stash_deposit(older_dir, other, &older_st, 0, 0)
          == RVN_ENDLESS_OK);
    char *older_path = join_path(older_dir, ledger_file);
    struct raw_file older = read_raw_file(older_path);

    create_ember_char(dir, ch, 331u, 1);
    create_ember_char(dir, other, 332u, 1);
    CHECK(rvn_endless_stash_init(&st, 0) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_stash_save(dir, &st) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_stash_deposit(dir, ch, &st, 0, 0) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_stash_deposit(dir, other, &st, 0, 0) == RVN_ENDLESS_OK);
    CHECK(older_st.stash_tx_seq == ch->last_stash_tx_seq &&
          older_st.stash_tx_seq < st.stash_tx_seq);
    CHECK(rvn_endless_char_load(dir, ch->char_id, loaded) == RVN_ENDLESS_OK);
    char *path = join_path(dir, ledger_file);
    write_raw_file(path, &older);
    CHECK(rvn_endless_char_load(dir, ch->char_id, loaded)
          == RVN_ENDLESS_ERR_STALE_STASH_SEQ);

    free(path);
    free(older.bytes);
    free(older_path);
    rvn_endless_stash_free(&older_st);
    rvn_endless_stash_free(&st);
    free(loaded);
    free(other);
    free(ch);
    free(older_dir);
    free(dir);
}

static void test_journal_recovery(const char *tmp_dir)
{
    enum {
        RECORD_CHAR = 0, RECORD_STASH = 1, RECORD_STASH_LEDGER = 2,
        RECORD_CHAR_LEDGER = 5
    };
    char *dir = join_path(tmp_dir, "journal_test");
    CHECK(mkdir(dir, 0700) == 0);
    struct rvn_endless_char *ch = allocate(sizeof *ch);
    struct rvn_endless_char *loaded_ch = allocate(sizeof *loaded_ch);
    struct rvn_endless_stash st = {0}, loaded_st = {0};
    create_ember_char(dir, ch, 301u, 1);
    CHECK(ch->char_claim_seq == 1);
    CHECK(rvn_endless_stash_init(&st, 0) == RVN_ENDLESS_OK);
    CHECK(st.stash_tx_seq == 0);
    CHECK(rvn_endless_stash_save(dir, &st) == RVN_ENDLESS_OK);
    CHECK(st.stash_tx_seq == 1);

    char *char_path = endless_char_path(dir, 301u);
    char *stash_path = join_path(dir, "endless/endless_stash_sc.estash");
    char *ledger_path = join_path(dir, "endless/ledgers/stash_sc.ledger");
    char *char_ledger_path = join_path(dir, "endless/ledgers/char_000000000000012d.ledger");
    char *journal_path = join_path(dir, "endless/ledgers/tx_journal.bin");
    struct raw_file bak_ch0 = read_raw_file(char_path);
    struct raw_file bak_st0 = read_raw_file(stash_path);
    struct raw_file bak_char_ledger = read_raw_file(char_ledger_path);
    CHECK(rvn_endless_stash_deposit(dir, ch, &st, 0, 0) == RVN_ENDLESS_OK);
    CHECK(st.stash_tx_seq == 2 && ch->last_stash_tx_seq == 2 && ch->char_claim_seq == 2);
    struct raw_file rec_ledger = read_raw_file(ledger_path);
    struct raw_file rec_char_ledger = read_raw_file(char_ledger_path);
    struct raw_file rec_ch1 = read_raw_file(char_path);
    struct raw_file rec_st1 = read_raw_file(stash_path);

    /* Simulate a crash after only the stash ledger was published. */
    write_raw_file(char_ledger_path, &bak_char_ledger);
    write_raw_file(char_path, &bak_ch0);
    write_raw_file(stash_path, &bak_st0);
    struct raw_file journal = {
        .len = 12 + 4 * 16 + rec_ledger.len + rec_char_ledger.len
             + rec_ch1.len + rec_st1.len + 8
    };
    journal.bytes = allocate(journal.len);
    memcpy(journal.bytes, "ETX1", 4);
    uint8_t *cursor = journal.bytes + 4;
    journal_write_le(&cursor, 1, 4);
    journal_write_le(&cursor, 4, 4);
    /* A rejected replay must leave even records preceding the stale ledger intact. */
    journal_write_entry(&cursor, RECORD_STASH, 0, &rec_st1);
    journal_write_entry(&cursor, RECORD_STASH_LEDGER, 0, &rec_ledger);
    journal_write_entry(&cursor, RECORD_CHAR_LEDGER, 301u, &rec_char_ledger);
    journal_write_entry(&cursor, RECORD_CHAR, 301u, &rec_ch1);
    CHECK(cursor == journal.bytes + journal.len - 8);
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_bytes(&hash, journal.bytes, journal.len - 8);
    journal_write_le(&cursor, rvn_hash_digest(&hash), 8);
    write_raw_file(journal_path, &journal);

    CHECK(rvn_endless_stash_load(dir, 0, &loaded_st) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_char_load(dir, 301u, loaded_ch) == RVN_ENDLESS_OK);
    CHECK(loaded_st.stash_tx_seq == 2 && loaded_st.item_count == 1);
    CHECK(loaded_ch->last_stash_tx_seq == 2 && loaded_ch->char_claim_seq == 2 &&
          loaded_ch->bag_count == 0);
    struct stat status;
    CHECK(lstat(journal_path, &status) == -1 && errno == ENOENT);

    journal.bytes[journal.len - 1] ^= 1u;
    write_raw_file(journal_path, &journal);
    CHECK(rvn_endless_stash_load(dir, 0, &loaded_st) == RVN_ENDLESS_ERR_CHECKSUM);
    CHECK(unlink(journal_path) == 0);

    /* Advance the durable stash, then replay the valid journal for sequence 2. */
    CHECK(rvn_endless_stash_withdraw(dir, ch, &st, 0, 0) == RVN_ENDLESS_OK);
    CHECK(st.stash_tx_seq == 3 && st.item_count == 0);
    struct raw_file newer_ledger = read_raw_file(ledger_path);
    journal.bytes[journal.len - 1] ^= 1u;
    write_raw_file(journal_path, &journal);
    CHECK(rvn_endless_stash_load(dir, 0, &loaded_st) == RVN_ENDLESS_ERR_STALE_STASH_SEQ);
    struct raw_file after_replay = read_raw_file(ledger_path);
    CHECK(after_replay.len == newer_ledger.len &&
          memcmp(after_replay.bytes, newer_ledger.bytes, newer_ledger.len) == 0);
    CHECK(unlink(journal_path) == 0);
    CHECK(rvn_endless_stash_load(dir, 0, &loaded_st) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_stash_digest(&loaded_st) == rvn_endless_stash_digest(&st));
    CHECK(rvn_endless_char_load(dir, 301u, loaded_ch) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_char_digest(loaded_ch) == rvn_endless_char_digest(ch));
    free(after_replay.bytes);
    free(newer_ledger.bytes);

    free(journal.bytes);
    free(rec_st1.bytes);
    free(rec_ch1.bytes);
    free(rec_char_ledger.bytes);
    free(rec_ledger.bytes);
    free(bak_char_ledger.bytes);
    free(bak_st0.bytes);
    free(bak_ch0.bytes);
    free(journal_path);
    free(char_ledger_path);
    free(ledger_path);
    free(stash_path);
    free(char_path);
    rvn_endless_stash_free(&loaded_st);
    rvn_endless_stash_free(&st);
    free(loaded_ch);
    free(ch);
    free(dir);
}

enum { PROC_DEPOSITS = 4, PROC_ROUND_TRIPS = 20 };

static void lock_worker(const char *dir, uint64_t id, int start_pipe[2])
{
    CHECK(close(start_pipe[1]) == 0);
    char byte;
    ssize_t n;
    do {
        n = read(start_pipe[0], &byte, 1);
    } while (n < 0 && errno == EINTR);
    CHECK(n == 0);
    CHECK(close(start_pipe[0]) == 0);

    struct rvn_endless_char *ch = allocate(sizeof *ch);
    struct rvn_endless_stash st = {0};
    CHECK(rvn_endless_char_load(dir, id, ch) == RVN_ENDLESS_OK);
    for (unsigned i = 0; i < PROC_ROUND_TRIPS; ++i) {
        const uint64_t seq = ch->char_claim_seq;
        CHECK(rvn_endless_char_save(dir, ch) == RVN_ENDLESS_OK);
        CHECK(ch->char_claim_seq == seq + 1);
        uint64_t digest = rvn_endless_char_digest(ch);
        CHECK(rvn_endless_char_load(dir, id, ch) == RVN_ENDLESS_OK);
        CHECK(rvn_endless_char_digest(ch) == digest);
        if (i < PROC_DEPOSITS) {
            enum rvn_endless_err err;
            unsigned attempts = 0;
            /* Each stale snapshot requires a new deposit by the other child. */
            do {
                CHECK(attempts++ <= PROC_DEPOSITS);
                CHECK(rvn_endless_stash_load(dir, 0, &st) == RVN_ENDLESS_OK);
                err = rvn_endless_stash_deposit(dir, ch, &st, 0, 0);
            } while (err == RVN_ENDLESS_ERR_STALE_STASH_SEQ);
            CHECK(err == RVN_ENDLESS_OK);
        }
    }
    rvn_endless_stash_free(&st);
    free(ch);
}

static int child_exited_successfully(pid_t pid)
{
    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void test_journal_recovery_and_multiprocess_lock(const char *tmp_dir)
{
    test_journal_recovery(tmp_dir);

    char *dir = join_path(tmp_dir, "proc_lock_test");
    CHECK(mkdir(dir, 0700) == 0);
    struct rvn_endless_char *ch = allocate(sizeof *ch);
    struct rvn_endless_stash st = {0};
    create_ember_char(dir, ch, 401u, PROC_DEPOSITS);
    create_ember_char(dir, ch, 402u, PROC_DEPOSITS);
    CHECK(rvn_endless_stash_init(&st, 0) == RVN_ENDLESS_OK);
    CHECK(st.stash_tx_seq == 0);
    CHECK(rvn_endless_stash_save(dir, &st) == RVN_ENDLESS_OK);
    CHECK(st.stash_tx_seq == 1);

    int start_pipe[2];
    CHECK(pipe(start_pipe) == 0);
    pid_t pid1 = fork();
    CHECK(pid1 >= 0);
    if (pid1 == 0) {
        lock_worker(dir, 401u, start_pipe);
        _exit(EXIT_SUCCESS);
    }
    pid_t pid2 = fork();
    if (pid2 == 0) {
        lock_worker(dir, 402u, start_pipe);
        _exit(EXIT_SUCCESS);
    }
    CHECK(close(start_pipe[0]) == 0);
    CHECK(close(start_pipe[1]) == 0);
    int child1_ok = child_exited_successfully(pid1);
    CHECK(pid2 > 0);
    int child2_ok = child_exited_successfully(pid2);
    CHECK(child1_ok && child2_ok);

    CHECK(rvn_endless_stash_load(dir, 0, &st) == RVN_ENDLESS_OK);
    CHECK(st.stash_tx_seq == 1 + 2 * PROC_DEPOSITS &&
          st.item_count == 2 * PROC_DEPOSITS);
    CHECK(rvn_endless_char_load(dir, 401u, ch) == RVN_ENDLESS_OK);
    CHECK(ch->bag_count == 0);
    CHECK(rvn_endless_char_load(dir, 402u, ch) == RVN_ENDLESS_OK);
    CHECK(ch->bag_count == 0);
    rvn_endless_stash_free(&st);
    free(ch);
    free(dir);
}

int main(void)
{
    char *tmp_dir = make_tmp_dir();
    char *rvm_path = join_path(tmp_dir, "Endless.rvm");
    uint64_t zero_drift_digest = test_gate_and_vanilla_zero_drift(tmp_dir);
    struct rvn_endless_manifest *manifest = test_manifest_diagnostics(rvm_path);
    uint64_t manifest_digest = rvn_endless_manifest_digest(manifest);
    test_vanilla_chr_import();
    test_strict_loot_filtering();

    struct rvn_endless_loot_db db;
    rvn_endless_loot_db_init(&db);
    const char *loot_def = rvn_endless_default_loot_def();
    CHECK(rvn_endless_loot_db_load_buf(&db, (const uint8_t *)loot_def, strlen(loot_def))
          == RVN_ENDLESS_OK);
    CHECK(db.affix_count == 18 && db.set_count == 5 && db.unique_count == 5 &&
          db.talisman_word_count == 4);
    CHECK(rvn_endless_loot_db_hash(&db) != 0);

    uint64_t mods_digest;
    uint64_t item_digest = test_itemization_combat_and_overlays(&db, &mods_digest);
    test_talisman_words(&db);
    test_altar(&db);
    test_stash_and_claim_ledgers(tmp_dir, manifest);
    test_ledger_tamper_and_symlink(tmp_dir);
    test_session_claim_validation(tmp_dir, manifest);
    test_stash_ledger_missing_character(tmp_dir);
    test_journal_recovery_and_multiprocess_lock(tmp_dir);

    rvn_endless_loot_db_free(&db);
    free(manifest);
    free(rvm_path);
    remove_tmp_dir(tmp_dir);
    free(tmp_dir);
    (void)rmdir(RVN_TEST_TMP_DIR);
    printf("ENDLESS_CORE_DIGEST zero_drift=%016" PRIx64 " item=%016" PRIx64
           " mods=%016" PRIx64 " manifest=%016" PRIx64 "\n",
           zero_drift_digest, item_digest, mods_digest, manifest_digest);
    return 0;
}
