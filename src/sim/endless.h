/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_ENDLESS_H
#define RVN_SIM_ENDLESS_H

#include <stddef.h>
#include <stdint.h>

#include "core/core.h"
#include "fmt/save.h"
#include "render/render.h"
#include "sim/combat.h"
#include "sim/spell.h"
#include "vfs/vfs.h"

#define RVN_ENDLESS_SIM_COMPAT_VERSION 1u
#define RVN_ENDLESS_MAX_MANIFEST_ENTRIES 64u
#define RVN_ENDLESS_NAME_CAP 48u
#define RVN_ENDLESS_MAX_AFFIXES_PER_ITEM 6u
#define RVN_ENDLESS_MAX_FIXED_AFFIXES 6u
#define RVN_ENDLESS_MAX_SOCKETS 4u
#define RVN_ENDLESS_CHAR_BAG_CAP 48u
#define RVN_ENDLESS_CHAR_EQ_SLOTS 12u
#define RVN_ENDLESS_STASH_CAP 128u
#define RVN_ENDLESS_STASH_LEDGER_MAX_CHARS 256u
#define RVN_ENDLESS_MAX_SEATS 4u
#define RVN_ENDLESS_DIAG_CAP 192u
#define RVN_ENDLESS_MAX_MASTERY 16u

enum rvn_endless_err {
    RVN_ENDLESS_OK = 0,
    RVN_ENDLESS_ERR_ARG,
    RVN_ENDLESS_ERR_DISABLED,
    RVN_ENDLESS_ERR_MODULE_MISSING,
    RVN_ENDLESS_ERR_IO,
    RVN_ENDLESS_ERR_FORMAT,
    RVN_ENDLESS_ERR_CHECKSUM,
    RVN_ENDLESS_ERR_OOM,
    RVN_ENDLESS_ERR_LIMIT,
    RVN_ENDLESS_ERR_VERSION_MISMATCH,
    RVN_ENDLESS_ERR_MANIFEST_MISMATCH,
    RVN_ENDLESS_ERR_MANIFEST_REORDERED,
    RVN_ENDLESS_ERR_MANIFEST_MISSING,
    RVN_ENDLESS_ERR_MANIFEST_EXTRA,
    RVN_ENDLESS_ERR_STALE_STASH_SEQ,
    RVN_ENDLESS_ERR_WORLD_ROLLBACK,
    RVN_ENDLESS_ERR_MODE_MISMATCH,
    RVN_ENDLESS_ERR_RANKED_FORBIDDEN,
    RVN_ENDLESS_ERR_HC_DEAD,
    RVN_ENDLESS_ERR_NO_SPACE,
    RVN_ENDLESS_ERR_COST,
    RVN_ENDLESS_ERR_RECIPE,
    RVN_ENDLESS_ERR_COMMITTED_RECOVERY,
    RVN_ENDLESS_ERR_TIER_LOCKED,
    RVN_ENDLESS_ERR_STITCH_FAILED,
    RVN_ENDLESS_ERR_UBER_INVALID,
    RVN_ENDLESS_ERR_DISQUALIFIED
};

/* Return a description of an Endless Mode status. */
const char *rvn_endless_strerror(enum rvn_endless_err err);

enum rvn_endless_tier {
    RVN_ENDLESS_TIER_NORMAL = 0,
    RVN_ENDLESS_TIER_NIGHTMARE = 1,
    RVN_ENDLESS_TIER_HELL = 2
};

enum rvn_endless_archetype {
    RVN_ARCH_LOCKE = 0,
    RVN_ARCH_NAVARRO = 1,
    RVN_ARCH_MORGANNA = 2,
    RVN_ARCH_BAYNE = 3,
    RVN_ARCH_COUNT = 4
};

enum rvn_endless_manifest_kind {
    RVN_EMAN_BASE_MANIFEST = 0,
    RVN_EMAN_ENDLESS_RVM,
    RVN_EMAN_DEF_PACK,
    RVN_EMAN_TEMPLATE_POOL,
    RVN_EMAN_RANKED_PRESET,
    RVN_EMAN_SEAT_SNAPSHOT
};

/* Identity and size of one manifest input. */
struct rvn_endless_manifest_entry {
    enum rvn_endless_manifest_kind kind;
    char name[64];
    uint64_t hash;
    uint64_t byte_len;
};

/* Ordered inputs required by a simulation compatibility version. */
struct rvn_endless_manifest {
    uint32_t sim_compat_version;
    uint32_t count;
    struct rvn_endless_manifest_entry entries[RVN_ENDLESS_MAX_MANIFEST_ENTRIES];
};

/* Ruleset activation status, module hash, and diagnostic. */
struct rvn_endless_gate_result {
    uint8_t active;
    uint64_t module_hash;
    char diag[RVN_ENDLESS_DIAG_CAP];
};

/* Check whether the toggle and module allow Endless Mode to activate. */
enum rvn_endless_err rvn_endless_gate_check(
    int ruleset_toggle, const char *endless_rvm_path,
    struct rvn_endless_gate_result *out);

/* Initialize an empty manifest for the current simulation version. */
void rvn_endless_manifest_init(struct rvn_endless_manifest *m);

/* Append an input with a known hash and size. */
enum rvn_endless_err rvn_endless_manifest_add(
    struct rvn_endless_manifest *m, enum rvn_endless_manifest_kind kind,
    const char *name, uint64_t hash, uint64_t byte_len);

/* Hash a VFS file and append its identity to the manifest. */
enum rvn_endless_err rvn_endless_manifest_add_vfs_file(
    struct rvn_endless_manifest *m, enum rvn_endless_manifest_kind kind,
    const struct rvn_vfs *vfs, const char *rel_path);

/* Compute the digest of the ordered manifest. */
uint64_t rvn_endless_manifest_digest(const struct rvn_endless_manifest *m);

/* Compare manifest versions, contents, and entry order. */
enum rvn_endless_err rvn_endless_manifest_verify(
    const struct rvn_endless_manifest *expected,
    const struct rvn_endless_manifest *actual, char *diag, size_t diag_cap);

enum rvn_endless_rarity {
    RVN_RARITY_NORMAL = 0,
    RVN_RARITY_MAGIC = 1,
    RVN_RARITY_RARE = 2,
    RVN_RARITY_SET = 3,
    RVN_RARITY_UNIQUE = 4
};

enum rvn_endless_item_base_class {
    RVN_EBASE_WEAPON = 1,
    RVN_EBASE_ARMOR = 2,
    RVN_EBASE_SHIELD = 3,
    RVN_EBASE_JEWELRY = 4,
    RVN_EBASE_TALISMAN = 5,
    RVN_EBASE_KEY = 6,
    RVN_EBASE_WAYSTONE = 7,
    RVN_EBASE_CHARM = 8
};

enum rvn_endless_talisman_tier {
    RVN_TALISMAN_NONE = 0,
    RVN_TALISMAN_CRACKED = 1,
    RVN_TALISMAN_PURE = 2,
    RVN_TALISMAN_ANCIENT = 3,
    RVN_TALISMAN_PRIMORDIAL = 4
};

enum rvn_endless_talisman_sym {
    RVN_TSYM_NONE = 0,
    RVN_TSYM_EMBER = 1,
    RVN_TSYM_FROST = 2,
    RVN_TSYM_STORM = 3,
    RVN_TSYM_WARD = 4,
    RVN_TSYM_SOUL = 5,
    RVN_TSYM_BLOOD = 6,
    RVN_TSYM_VOID = 7,
    RVN_TSYM_SUN = 8
};

enum rvn_endless_affix_kind {
    RVN_AFFIX_NONE = 0,
    RVN_AFFIX_COMBO_WINDOW_TICKS,
    RVN_AFFIX_FINISHER_AOE_PCT,
    RVN_AFFIX_FINISHER_LEECH_PCT,
    RVN_AFFIX_FINISHER_NOVA_DMG,
    RVN_AFFIX_PERFECT_BLOCK_MANA,
    RVN_AFFIX_PERFECT_BLOCK_COUNTER,
    RVN_AFFIX_COMBO3_SPELL_PROC,
    RVN_AFFIX_TALISMAN_MASTERY,
    RVN_AFFIX_SPELL_WEAVE_RECOVERY,
    RVN_AFFIX_FREE_TALISMAN_CHARGE,
    RVN_AFFIX_FLAT_DAMAGE,
    RVN_AFFIX_ARMOR_PROT,
    RVN_AFFIX_ALL_RESIST,
    RVN_AFFIX_MAGIC_FIND,
    RVN_AFFIX_ALL_SKILLS,
    RVN_AFFIX_MAX_HP,
    RVN_AFFIX_MAX_MANA,
    RVN_AFFIX_LIFE_ON_HIT,
    RVN_AFFIX_COUNT
};

enum rvn_endless_set_theme {
    RVN_SET_THEME_NONE = 0,
    RVN_SET_THEME_LOCKE = 1,
    RVN_SET_THEME_NAVARRO = 2,
    RVN_SET_THEME_MORGANNA = 3,
    RVN_SET_THEME_BAYNE = 4,
    RVN_SET_THEME_AHKUILON = 5
};

#define RVN_EPROC_FINISHER_AOE 0x0001u
#define RVN_EPROC_FINISHER_LEECH 0x0002u
#define RVN_EPROC_FINISHER_NOVA 0x0004u
#define RVN_EPROC_BLOCK_MANA 0x0008u
#define RVN_EPROC_BLOCK_COUNTER 0x0010u
#define RVN_EPROC_COMBO3_SPELL 0x0020u
#define RVN_EPROC_SPELL_WEAVE 0x0040u
#define RVN_EPROC_FREE_TALISMAN 0x0080u

/* An applied affix and its resolved value. */
struct rvn_endless_affix_val {
    uint16_t affix_id;
    uint8_t kind;
    uint8_t reserved;
    int32_t value;
};

/* Symbol and tier of a talisman inserted into a socket. */
struct rvn_endless_socket_talisman {
    uint8_t symbol;
    uint8_t tier;
    uint16_t reserved;
};

/* Item instance with its base type, rarity, sockets, and affixes. */
struct rvn_endless_item {
    uint32_t base_type_id;
    uint8_t base_class, rarity, ilvl, flags;
    uint16_t set_id, unique_id, talisman_word_id;
    uint8_t talisman_sym, talisman_tier;
    uint8_t socket_count, socketed_count;
    struct rvn_endless_socket_talisman sockets[RVN_ENDLESS_MAX_SOCKETS];
    uint8_t affix_count;
    struct rvn_endless_affix_val affixes[RVN_ENDLESS_MAX_AFFIXES_PER_ITEM];
    char name[RVN_ENDLESS_NAME_CAP];
};

/* Affix eligibility, selection weight, and value range. */
struct rvn_endless_affix_def {
    uint16_t id;
    uint8_t kind;
    uint8_t is_suffix;
    uint8_t min_ilvl;
    uint8_t max_ilvl;
    uint16_t weight;
    uint32_t slot_mask;
    int32_t min_val;
    int32_t max_val;
    char name[RVN_ENDLESS_NAME_CAP];
};

/* Item set with bonuses for equipping two or three pieces. */
struct rvn_endless_set_def {
    uint16_t id;
    uint8_t theme;
    uint8_t pieces;
    uint8_t bonus2_kind;
    uint8_t bonus3_kind;
    int32_t bonus2_val;
    int32_t bonus3_val;
    char name[RVN_ENDLESS_NAME_CAP];
};

/* Unique item eligibility, sockets, and fixed affixes. */
struct rvn_endless_unique_def {
    uint16_t id;
    uint32_t base_type_id;
    uint8_t base_class;
    uint8_t min_ilvl;
    uint16_t weight;
    uint8_t sockets;
    uint8_t affix_count;
    struct rvn_endless_affix_val affixes[RVN_ENDLESS_MAX_FIXED_AFFIXES];
    char name[RVN_ENDLESS_NAME_CAP];
};

/* Ordered socket requirements and fixed affixes for a talisman word. */
struct rvn_endless_talisman_word_def {
    uint16_t id;
    uint32_t base_mask;
    uint8_t socket_count;
    uint8_t seq_sym[RVN_ENDLESS_MAX_SOCKETS];
    uint8_t seq_min_tier[RVN_ENDLESS_MAX_SOCKETS];
    uint8_t affix_count;
    struct rvn_endless_affix_val affixes[RVN_ENDLESS_MAX_FIXED_AFFIXES];
    char name[RVN_ENDLESS_NAME_CAP];
};

/* Loaded definitions for loot generation and gear effects. */
struct rvn_endless_loot_db {
    struct rvn_endless_affix_def *affixes;
    uint32_t affix_count;
    struct rvn_endless_set_def *sets;
    uint32_t set_count;
    struct rvn_endless_unique_def *uniques;
    uint32_t unique_count;
    struct rvn_endless_talisman_word_def *talisman_words;
    uint32_t talisman_word_count;
};

/* Initialize an empty loot database. */
void rvn_endless_loot_db_init(struct rvn_endless_loot_db *db);

/* Release the loaded loot definitions. */
void rvn_endless_loot_db_free(struct rvn_endless_loot_db *db);

/* Load loot definitions from a byte buffer. */
enum rvn_endless_err rvn_endless_loot_db_load_buf(
    struct rvn_endless_loot_db *db, const uint8_t *buf, size_t len);

/* Load loot definitions from a VFS path. */
enum rvn_endless_err rvn_endless_loot_db_load_vfs(
    struct rvn_endless_loot_db *db, const struct rvn_vfs *vfs, const char *path);

/* Compute a hash of the loaded loot definitions. */
uint64_t rvn_endless_loot_db_hash(const struct rvn_endless_loot_db *db);

/* Return the built-in loot definition text. */
const char *rvn_endless_default_loot_def(void);

/* Roll an item with the supplied RNG. Pass -1 to roll its rarity. */
enum rvn_endless_err rvn_endless_roll_item(
    const struct rvn_endless_loot_db *db, struct rvn_rng *rng,
    uint32_t base_type_id, uint8_t base_class, uint8_t ilvl,
    int32_t magic_find_pct, int forced_rarity_or_neg1,
    struct rvn_endless_item *out);

/* Create a talisman with the specified symbol and tier. */
enum rvn_endless_err rvn_endless_make_talisman(
    uint8_t symbol, uint8_t tier, struct rvn_endless_item *out);

/* Insert a talisman and check for a matching talisman word. */
enum rvn_endless_err rvn_endless_socket_insert(
    struct rvn_endless_item *base, const struct rvn_endless_item *talisman,
    const struct rvn_endless_loot_db *db);

/* Append an item's state to an existing hash. */
void rvn_endless_item_hash(const struct rvn_endless_item *it,
                          struct rvn_hash *h);

/* Compute an item's standalone digest. */
uint64_t rvn_endless_item_digest(const struct rvn_endless_item *it);

/* Return the RGB color and additive setting for a rarity overlay. */
void rvn_endless_rarity_color(enum rvn_endless_rarity r,
                             uint8_t out_rgb[3], uint8_t *out_additive);

/* Apply rarity overlay settings to a world sprite. */
void rvn_endless_apply_rarity_overlay(enum rvn_endless_rarity r,
                                     struct rvn_world_sprite *sprite);

/* Totals from equipped affixes, set bonuses, and talisman words. */
struct rvn_endless_combat_mods {
    int32_t affix_totals[RVN_AFFIX_COUNT];
    uint32_t active_set_bonuses;
    uint32_t active_talisman_words;
};

/* Triggered combat effects and their resolved amounts. */
struct rvn_endless_proc_event {
    uint32_t flags;
    int32_t bonus_dmg, aoe_dmg, leech_hp, mana_restored, counter_dmg;
    int32_t cooldown_saved;
    uint8_t free_charge;
};

/* Summarize modifiers from valid equipment slots. */
void rvn_endless_gear_summary(
    const struct rvn_endless_item *equipped, const uint8_t *equipped_valid,
    size_t eq_count, const struct rvn_endless_loot_db *db,
    struct rvn_endless_combat_mods *out);

/* Resolve Endless Mode effects for a landed hit. */
void rvn_endless_combat_on_hit(
    int endless_active, const struct rvn_endless_combat_mods *mods,
    struct rvn_combatant *attacker, struct rvn_combatant *defender,
    uint8_t combo_step, int is_finisher, int32_t base_dmg, struct rvn_rng *rng,
    struct rvn_endless_proc_event *out);

/* Resolve Endless Mode effects for a block. */
void rvn_endless_combat_on_block(
    int endless_active, const struct rvn_endless_combat_mods *mods,
    struct rvn_combatant *blocker, struct rvn_combatant *attacker,
    int is_perfect_block, struct rvn_rng *rng,
    struct rvn_endless_proc_event *out);

/* Resolve Endless Mode spell effects and scaled damage. */
void rvn_endless_combat_on_spell(
    int endless_active, const struct rvn_endless_combat_mods *mods,
    struct rvn_combatant *caster, struct rvn_char_sheet *sheet, int32_t base_dmg,
    struct rvn_rng *rng, int32_t *out_scaled_dmg,
    struct rvn_endless_proc_event *out);

/* Character sidecar state, including progression, inventory, and gear. */
struct rvn_endless_char {
    uint32_t version;
    uint64_t char_id;
    char name[RVN_ENDLESS_NAME_CAP];
    uint8_t archetype, is_hardcore, hc_dead, unlocked_tier;
    uint32_t level;
    uint64_t xp;
    uint32_t gold;
    int32_t stats[6], skills[11];
    uint32_t respec_tokens;
    uint8_t mastery_ranks[RVN_ENDLESS_MAX_MASTERY];
    uint64_t last_stash_tx_seq;
    uint64_t char_claim_seq;
    uint64_t source_chr_hash;
    uint32_t bag_count;
    struct rvn_endless_item bag[RVN_ENDLESS_CHAR_BAG_CAP];
    uint8_t eq_valid[RVN_ENDLESS_CHAR_EQ_SLOTS];
    struct rvn_endless_item eq[RVN_ENDLESS_CHAR_EQ_SLOTS];
};

/* Latest shared stash transaction recorded for a character. */
struct rvn_endless_stash_char_seq {
    uint64_t char_id;
    uint64_t last_stash_tx_seq;
};

/* Shared stash sidecar state for one hardcore setting. */
struct rvn_endless_stash {
    uint32_t version;
    uint8_t is_hardcore;
    uint64_t stash_tx_seq;
    uint32_t gold;
    uint32_t item_count;
    struct rvn_endless_item *items;
};

/* Session sidecar state, including seat assignments and world progress. */
struct rvn_endless_session {
    uint32_t version;
    uint64_t session_id, world_seed, world_claim_seq;
    uint8_t ascension_tier, is_hardcore, is_ranked, players_n, active_seat_mask;
    uint64_t seat_char_ids[RVN_ENDLESS_MAX_SEATS];
    uint32_t current_floor, surge_area_idx;
    int32_t surge_bonus_lvl;
    uint64_t sim_tick;
    struct rvn_endless_manifest manifest;
    uint32_t seed_rerolls, waystone_mods, active_floor_depth;
    uint8_t uber_portal_open, uber_bosses_cleared;
};

enum rvn_endless_altar_op {
    RVN_ALTAR_UPGRADE_TALISMAN = 0,
    RVN_ALTAR_REROLL_RARE,
    RVN_ALTAR_PUNCH_SOCKET,
    RVN_ALTAR_TARGETED_CRAFT,
    RVN_ALTAR_UBER_PORTAL
};

/* Altar operation, input bag slots, and crafting options. */
struct rvn_endless_altar_req {
    enum rvn_endless_altar_op op;
    uint32_t bag_idx[3];
    uint32_t idx_count;
    uint8_t target_archetype;
    uint8_t use_shared_stash;
};

/* Initialize a new Endless Mode character. */
void rvn_endless_char_create(
    struct rvn_endless_char *ch, uint64_t char_id, const char *name,
    enum rvn_endless_archetype arch, int is_hardcore);

/* Initialize an Endless Mode character from a vanilla character record. */
enum rvn_endless_err rvn_endless_char_import_vanilla_chr(
    const struct rvn_chr *chr, uint64_t char_id, struct rvn_endless_char *out);

/* Compute a digest of character state. */
uint64_t rvn_endless_char_digest(const struct rvn_endless_char *ch);

/* Initialize an empty shared stash for the specified hardcore setting. */
enum rvn_endless_err rvn_endless_stash_init(struct rvn_endless_stash *st,
                                          int is_hardcore);

/* Release shared stash item storage. */
void rvn_endless_stash_free(struct rvn_endless_stash *st);

/* Compute a digest of shared stash state. */
uint64_t rvn_endless_stash_digest(const struct rvn_endless_stash *st);

/* Initialize session state with a seed, tier, and mode settings. */
void rvn_endless_session_init(
    struct rvn_endless_session *s, uint64_t session_id, uint64_t world_seed,
    enum rvn_endless_tier tier, int is_hardcore, int is_ranked);

/* Compute a digest of session state. */
uint64_t rvn_endless_session_digest(const struct rvn_endless_session *s);

/* Write a character sidecar under the save root and advance its sequence number. */
enum rvn_endless_err rvn_endless_char_save(
    const char *save_root, struct rvn_endless_char *ch);

/* Load a character sidecar by character ID. */
enum rvn_endless_err rvn_endless_char_load(
    const char *save_root, uint64_t char_id, struct rvn_endless_char *out);

/* Write the shared stash sidecar under the save root and advance its sequence number. */
enum rvn_endless_err rvn_endless_stash_save(
    const char *save_root, struct rvn_endless_stash *st);

/* Load the shared stash for the specified hardcore setting.
 * On entry, *out must be zero-initialized or initialized via rvn_endless_stash_init. */
enum rvn_endless_err rvn_endless_stash_load(
    const char *save_root, int is_hardcore, struct rvn_endless_stash *out);

/* Move a bag item to the shared stash and persist the transaction. */
enum rvn_endless_err rvn_endless_stash_deposit(
    const char *save_root, struct rvn_endless_char *ch,
    struct rvn_endless_stash *st, uint32_t bag_idx, int is_ranked);

/* Move a shared stash item to the bag and persist the transaction. */
enum rvn_endless_err rvn_endless_stash_withdraw(
    const char *save_root, struct rvn_endless_char *ch,
    struct rvn_endless_stash *st, uint32_t stash_idx, int is_ranked);

/* Persist a new session under the save root. */
enum rvn_endless_err rvn_endless_session_create(
    const char *save_root, struct rvn_endless_session *s);

/* Persist a world claim and the affected character state. */
enum rvn_endless_err rvn_endless_session_commit_claim(
    const char *save_root, struct rvn_endless_session *s,
    struct rvn_endless_char *touched_chars, size_t touched_count);

/* Load a session and verify its saved manifest against current inputs. */
enum rvn_endless_err rvn_endless_session_load(
    const char *save_root, uint64_t session_id,
    const struct rvn_endless_manifest *current_manifest,
    struct rvn_endless_session *out, char *diag, size_t diag_cap);

/* Apply an altar recipe and report the resulting bag slot. */
enum rvn_endless_err rvn_endless_altar_transmute(
    struct rvn_endless_char *ch, const struct rvn_endless_loot_db *db,
    const struct rvn_endless_altar_req *req, int is_ranked, struct rvn_rng *rng,
    uint32_t *out_bag_idx);

struct rvn_walkmap;
struct rvn_coop_world;

/* Monster multipliers, resistance penalty magnitude and item-level ceiling. */
struct rvn_endless_tier_scaling {
    int32_t monster_hp_pct, monster_dmg_pct, aggression_pct, res_penalty_pct;
    uint8_t max_ilvl;
};

/* Look up tier scaling, with Normal as the fallback. */
void rvn_endless_tier_scaling(enum rvn_endless_tier tier,
                             struct rvn_endless_tier_scaling *out);
/* Check living status, mode and access for a candidate seat. */
enum rvn_endless_err rvn_endless_admit_seat(const struct rvn_endless_session *s,
                                          const struct rvn_endless_char *ch);
/* Check every candidate seat and reject duplicate characters. */
enum rvn_endless_err rvn_endless_admit_party(const struct rvn_endless_session *s,
    const struct rvn_endless_char *chars, size_t count);
/* Unlock s->ascension_tier + 1 and award +1 respec_tokens on every active,
 * living participating character sidecar that lacks that tier, via an atomic
 * claim advancing s->world_claim_seq. Keep s->ascension_tier pinned to this
 * world session's difficulty so each tier has independent world progress.
 * Enter the newly unlocked tier by starting or loading a session of that tier. */
enum rvn_endless_err rvn_endless_unlock_next_tier(const char *save_root,
    struct rvn_endless_session *s, struct rvn_endless_char *active_chars, size_t count);
/* Start a fresh session with the next deterministic seed. Ranked seeds are fixed. */
enum rvn_endless_err rvn_endless_reroll_world_seed(const char *save_root_opt,
    const struct rvn_endless_session *cur, uint64_t new_session_id,
    struct rvn_endless_session *out_new);

#define RVN_ENDLESS_SURGE_AREA_COUNT 14u
/* Return the area name, or NULL for an out-of-range index. */
const char *rvn_endless_surge_area_name(uint32_t area_idx);
/* Update the surge for the current tick period using active living seats. */
enum rvn_endless_err rvn_endless_compute_surge(struct rvn_endless_session *s,
    uint32_t period_ticks, const struct rvn_endless_char *chars, size_t count,
    const char **out_area_name);

enum rvn_endless_elite_mod {
    RVN_ENDLESS_ELITE_EXTRA_FAST = 1u << 0,
    RVN_ENDLESS_ELITE_ELEMENTAL_ENCHANTED = 1u << 1,
    RVN_ENDLESS_ELITE_AURA_ENCHANTED = 1u << 2,
    RVN_ENDLESS_ELITE_MANA_BURN = 1u << 3,
    RVN_ENDLESS_ELITE_STONE_SKIN = 1u << 4,
    RVN_ENDLESS_ELITE_GUARD_BREAKER = 1u << 5,
    RVN_ENDLESS_ELITE_TELEPORTING = 1u << 6
};

/* Roll distinct modifiers from a seed local to the encounter. */
uint32_t rvn_endless_roll_elite_pack(uint64_t world_seed, uint64_t encounter_id,
                                    int is_unique);
/* Return 1 and write the destination if terrain and the active leash permit it. */
int rvn_endless_resolve_teleport(const struct rvn_walkmap *wm,
    const struct rvn_coop_world *cw, int32_t cur_z, int32_t cand_x, int32_t cand_y,
    int32_t *out_x, int32_t *out_y);

#define RVN_ENDLESS_KEY_BASE_ID 9500u
#define RVN_ENDLESS_SOULSTONE_BASE_ID 9600u
#define RVN_ENDLESS_ITEM_SOULSTONE_AURA 1u

/* Construct one of the three indexed Relic Keys. */
enum rvn_endless_err rvn_endless_make_relic_key(uint8_t key_idx,
                                               struct rvn_endless_item *out);
/* Construct the unique Soulstone Charm with skill, resistance and aura bonuses. */
enum rvn_endless_err rvn_endless_make_soulstone_charm(struct rvn_endless_item *out);

#define RVN_ETPL_W 16u
#define RVN_ETPL_H 16u
#define RVN_EFLOOR_GRID_CHUNKS 3u
#define RVN_EFLOOR_W 48u
#define RVN_EFLOOR_H 48u
#define RVN_ENDLESS_MAX_TEMPLATES 64u
#define RVN_ENDLESS_STITCH_MAX_ATTEMPTS 8u
#define RVN_ENDLESS_FLOOR_MAX_LOOT 8u
#define RVN_ENDLESS_WAYSTONE_BASE_ID 9700u

enum rvn_endless_tileset {
    RVN_ETILE_CAVE = 0,
    RVN_ETILE_DUNGEON,
    RVN_ETILE_LABYRINTH,
    RVN_ETILE_RUINS,
    RVN_ETILE_KEEP,
    RVN_ETILE_TOWER,
    RVN_ETILE_ARAKNA,
    RVN_ETILE_COUNT
};

enum {
    RVN_CONN_N = 1u << 0,
    RVN_CONN_E = 1u << 1,
    RVN_CONN_S = 1u << 2,
    RVN_CONN_W = 1u << 3
};

enum rvn_endless_room_role {
    RVN_EROOM_ENTRANCE = 0,
    RVN_EROOM_CORRIDOR,
    RVN_EROOM_CHAMBER,
    RVN_EROOM_GUARDIAN,
    RVN_EROOM_EXIT,
    RVN_EROOM_FALLBACK
};

enum rvn_endless_waystone_mod {
    RVN_WAYSTONE_NONE = 0,
    RVN_WAYSTONE_CURSED_LIGHT = 1u << 0,
    RVN_WAYSTONE_HASTE = 1u << 1,
    RVN_WAYSTONE_EXTRA_ELITES = 1u << 2,
    RVN_WAYSTONE_FORTIFIED = 1u << 3
};

struct rvn_endless_depth_stats {
    int32_t monster_level, monster_hp_pct, monster_dmg_pct, magic_find_pct,
        talisman_tier_bonus, elite_pack_bonus;
    uint8_t cursed_lighting;
};

struct rvn_endless_template {
    uint32_t id;
    uint8_t tileset, role, conn_mask, is_fallback;
    char name[RVN_ENDLESS_NAME_CAP];
    uint8_t cells[RVN_ETPL_H][RVN_ETPL_W];
};

struct rvn_endless_template_pool {
    struct rvn_endless_template *templates;
    uint32_t count, cap;
};

struct rvn_endless_pt { int32_t gx, gy; };

struct rvn_endless_floor {
    uint64_t world_seed;
    uint32_t floor_depth, waystone_mods, attempt_used;
    uint8_t tileset, used_fallback, attempt_failures;
    uint8_t cells[RVN_EFLOOR_H][RVN_EFLOOR_W];
    struct rvn_endless_pt entrance, seat_spawns[RVN_ENDLESS_MAX_SEATS],
        guardian_spawn, guardian_arena, exit_tile, waystone_drop_tile,
        loot_tiles[RVN_ENDLESS_FLOOR_MAX_LOOT];
    uint32_t route_len, chunk_ids[RVN_EFLOOR_GRID_CHUNKS][RVN_EFLOOR_GRID_CHUNKS];
    uint64_t gen_elapsed_us;
    struct rvn_endless_depth_stats scaling;
};

/* Return the name of an Endless tileset. */
const char *rvn_endless_tileset_name(enum rvn_endless_tileset ts);

/* Compute floor scaling for the tier, depth and Waystone modifiers. */
void rvn_endless_depth_scale(enum rvn_endless_tier tier, uint32_t floor_depth,
    uint32_t waystone_mods, struct rvn_endless_depth_stats *out);

/* Construct a Waystone for the supplied depth and modifiers. */
enum rvn_endless_err rvn_endless_make_waystone(uint32_t floor_depth, uint32_t mods,
    struct rvn_endless_item *out);

/* Initialize an empty room template pool. */
void rvn_endless_pool_init(struct rvn_endless_template_pool *pool);

/* Release the room templates and reset the pool. */
void rvn_endless_pool_free(struct rvn_endless_template_pool *pool);

/* Return the built-in room template definition text. */
const char *rvn_endless_default_templates_def(void);

/* Load the built-in room templates into the pool. */
enum rvn_endless_err rvn_endless_pool_load_default(
    struct rvn_endless_template_pool *pool);

/* Load room templates from a definition buffer. */
enum rvn_endless_err rvn_endless_pool_load_buf(
    struct rvn_endless_template_pool *pool, const uint8_t *buf, size_t len);

/* Load room templates from a VFS definition file. */
enum rvn_endless_err rvn_endless_pool_load_vfs(
    struct rvn_endless_template_pool *pool, const struct rvn_vfs *vfs,
    const char *path);

/* Compute the digest of the room template pool. */
uint64_t rvn_endless_pool_hash(const struct rvn_endless_template_pool *pool);

/* Validate the room template pool and report any failure. */
enum rvn_endless_err rvn_endless_pool_validate(
    const struct rvn_endless_template_pool *pool, char *diag, size_t diag_cap);

/* Stitch and validate a seeded floor, with bounded retries and a fallback. */
enum rvn_endless_err rvn_endless_stitch_floor(
    const struct rvn_endless_template_pool *pool, enum rvn_endless_tileset ts,
    enum rvn_endless_tier tier, uint64_t world_seed, uint32_t floor_depth,
    uint32_t waystone_mods, uint8_t force_fail_attempts,
    struct rvn_endless_floor *out, char *diag, size_t diag_cap);

/* Compute the deterministic digest of a generated floor. */
uint64_t rvn_endless_floor_digest(const struct rvn_endless_floor *floor);

/* Generate the destination floor and consume the activating Waystone on success. */
enum rvn_endless_err rvn_endless_enter_floor(const char *save_root_opt,
    struct rvn_endless_session *s, struct rvn_endless_char *activator,
    uint32_t waystone_bag_idx, const struct rvn_endless_template_pool *pool,
    enum rvn_endless_tileset ts, struct rvn_rng *rng, uint8_t force_fail_attempts,
    struct rvn_endless_floor *out_floor, char *diag, size_t diag_cap);

#define RVN_ENDLESS_UBER_GRID_W 48u
#define RVN_ENDLESS_UBER_GRID_H 48u
#define RVN_ENDLESS_UBER_ARENAS 3u

struct rvn_endless_uber_pt { int32_t gx, gy; };

/* Ordered waypoints on a flat walkability grid (1 walkable, 0 blocked). */
struct rvn_endless_uber_circuit {
    uint8_t cells[RVN_ENDLESS_UBER_GRID_H][RVN_ENDLESS_UBER_GRID_W];
    struct rvn_endless_uber_pt entrance;
    struct rvn_endless_uber_pt boss_arenas[RVN_ENDLESS_UBER_ARENAS];
    struct rvn_endless_uber_pt boss_spawns[RVN_ENDLESS_UBER_ARENAS];
    struct rvn_endless_uber_pt triggers[RVN_ENDLESS_UBER_ARENAS];
    struct rvn_endless_uber_pt transitions[RVN_ENDLESS_UBER_ARENAS - 1u];
    struct rvn_endless_uber_pt reward_tile, return_portal;
    int32_t viewport_w, viewport_h;
};

/* Generate a deterministic three-arena circuit. */
void rvn_endless_uber_default_circuit(struct rvn_endless_uber_circuit *out,
                                      uint64_t seed);
/* Validate four-seat clearance and return the total route length in grid steps. */
enum rvn_endless_err rvn_endless_uber_validate_circuit(
    const struct rvn_endless_uber_circuit *circuit, uint32_t *out_route_len,
    char *diag, size_t diag_cap);
/* Validate the route, consume one key of each kind and open the portal atomically. */
enum rvn_endless_err rvn_endless_uber_activate(const char *save_root_opt,
    struct rvn_endless_session *s, struct rvn_endless_char *activator,
    struct rvn_rng *rng, const struct rvn_endless_uber_circuit *circuit,
    char *diag, size_t diag_cap);
/* Commit the next boss clear in arena order, starting at index zero. */
enum rvn_endless_err rvn_endless_uber_record_boss(const char *save_root_opt,
    struct rvn_endless_session *s, uint8_t boss_idx);
/* Award one charm per supplied active living character and close the cleared portal. */
enum rvn_endless_err rvn_endless_uber_claim_reward(const char *save_root_opt,
    struct rvn_endless_session *s, struct rvn_endless_char *chars, size_t count);

#define RVN_ENDLESS_MAX_LEVEL 99u
#define RVN_ENDLESS_MASTERY_PATH_COUNT 5u
#define RVN_ENDLESS_MASTERY_MAX_RANK 5u

enum rvn_endless_mastery_path {
    RVN_EMASTERY_DUELIST = 0, RVN_EMASTERY_BRUISER, RVN_EMASTERY_SPELLSWORD,
    RVN_EMASTERY_CHAIN_CASTER, RVN_EMASTERY_SUMMONER
};

struct rvn_endless_mastery_node_info {
    uint8_t slot, path, max_rank;
    const char *name;
};

struct rvn_endless_mastery_bonus {
    int32_t melee_finisher_pct, bleed_pct, block_counter_pct, combo_weave_pct;
    int32_t spell_chain_pct, summon_power_pct, armor_pct, all_resist_pct;
    uint32_t active_paths_mask;
};

uint64_t rvn_endless_xp_for_level(uint32_t level);
enum rvn_endless_err rvn_endless_grant_xp(struct rvn_endless_char *ch,
    uint64_t xp_delta, uint64_t *out_applied_xp);
uint32_t rvn_endless_mastery_points_available(const struct rvn_endless_char *ch);
const struct rvn_endless_mastery_node_info *rvn_endless_mastery_node_meta(
    enum rvn_endless_archetype arch, uint8_t slot);
enum rvn_endless_err rvn_endless_mastery_allocate(struct rvn_endless_char *ch,
    uint8_t slot, uint8_t ranks);
void rvn_endless_mastery_bonuses(const struct rvn_endless_char *ch,
    struct rvn_endless_mastery_bonus *out);
enum rvn_endless_err rvn_endless_respec(const char *save_root_opt,
    struct rvn_endless_session *s_opt, struct rvn_endless_char *ch);

#define RVN_ENDLESS_SOLO_PLAYERS_MAX 8u
#define RVN_ENDLESS_FALLEN_CAP 512u

struct rvn_endless_players_scaling {
    uint8_t effective_players;
    int32_t monster_hp_pct, xp_pct, no_drop_pct;
};

uint8_t rvn_endless_effective_players(uint8_t active_seat_count,
    uint8_t requested_players_n);
enum rvn_endless_err rvn_endless_players_scaling(uint8_t players_n,
    struct rvn_endless_players_scaling *out);
uint32_t rvn_endless_encode_players_cmd(uint8_t players_n);
int rvn_endless_decode_players_cmd(uint32_t encoded_cmd, uint8_t *out_players_n);

struct rvn_endless_fallen_entry {
    uint64_t char_id, death_tick, xp;
    uint32_t level;
    uint8_t archetype, ascension_tier;
    char name[RVN_ENDLESS_NAME_CAP], cause[RVN_ENDLESS_NAME_CAP];
};

enum rvn_endless_err rvn_endless_hc_kill(const char *save_root,
    struct rvn_endless_session *s_opt, struct rvn_endless_char *victim,
    struct rvn_endless_char *recipients, size_t recipient_count,
    int allow_corpse_loot, uint64_t death_tick, const char *cause);
/* Load the Hall in commit order. The caller frees the returned array. */
enum rvn_endless_err rvn_endless_fallen_load(const char *save_root,
    struct rvn_endless_fallen_entry **out_entries, size_t *out_count);

enum rvn_endless_challenge_obj {
    RVN_COBJ_CAMPAIGN_CLEAR = 0, RVN_COBJ_UBER_CLEAR, RVN_COBJ_ABYSSAL_RACE,
    RVN_COBJ_ABYSSAL_TIMED
};

enum rvn_endless_entry_policy {
    RVN_EPOLICY_FRESH_SSF = 0, RVN_EPOLICY_PRESET_ID, RVN_EPOLICY_OPEN_IMPORT
};

enum rvn_endless_ranked_status {
    RVN_RANKED_ACTIVE = 0, RVN_RANKED_COMPLETED, RVN_RANKED_FAILED,
    RVN_RANKED_SCORED_LOCKOUT, RVN_RANKED_DISQUALIFIED
};

struct rvn_endless_ranked_preset {
    char preset_id[RVN_ENDLESS_NAME_CAP];
    uint32_t seat_count;
    struct rvn_endless_char seats[RVN_ENDLESS_MAX_SEATS];
};

struct rvn_endless_ranked_config {
    uint64_t run_id, challenge_seed;
    enum rvn_endless_challenge_obj objective_type;
    uint32_t target_floor;
    uint64_t tick_limit;
    uint8_t starting_tier, is_hardcore, allow_shared_stash, seat_count, players_n;
    enum rvn_endless_archetype seat_archetypes[RVN_ENDLESS_MAX_SEATS];
    uint32_t waystone_mods;
    uint8_t allow_midrun_players_change, players_min, players_max;
    uint8_t scaling_tier_min, scaling_tier_max;
    enum rvn_endless_entry_policy entry_policy;
    char preset_id[RVN_ENDLESS_NAME_CAP];
    struct rvn_endless_ranked_preset preset;
    struct rvn_endless_manifest manifest;
};

struct rvn_endless_ranked_slot {
    struct rvn_endless_session session;
    struct rvn_endless_char seats[RVN_ENDLESS_MAX_SEATS];
    uint32_t seat_count, cleared_floors;
    uint64_t milestone_tick, combined_party_xp, rng_state;
    uint8_t status, has_fallen;
    struct rvn_endless_fallen_entry fallen[RVN_ENDLESS_MAX_SEATS];
    uint32_t fallen_count;
};

struct rvn_endless_ranked_ledger {
    uint64_t run_id, bucket_key, starting_state_hash, save_seq;
    uint32_t sim_compat_version;
    uint8_t in_progress, disqualified, status;
};

struct rvn_endless_ranked_trace {
    const uint32_t *inputs;
    size_t tick_count;
    uint32_t cleared_floors;
    uint64_t milestone_tick, combined_party_xp, replay_digest;
    uint8_t objective_met, all_hc_dead;
};

struct rvn_endless_ranked_entry {
    uint64_t entry_seq, run_id, bucket_key, starting_state_hash, terminal_tick;
    uint64_t milestone_tick, combined_party_xp, replay_digest;
    uint32_t cleared_floors;
    uint8_t objective_type, status;
};

/* Hash the canonical preset and its ordered seats. */
uint64_t rvn_endless_ranked_preset_hash(const struct rvn_endless_ranked_preset *preset);
/* Resolve the challenge manifest from the mounted content and starting state. */
enum rvn_endless_err rvn_endless_ranked_init_manifest(
    struct rvn_endless_ranked_config *config, const struct rvn_endless_manifest *mounted);
/* Hash the resolved starting state in seat order. */
uint64_t rvn_endless_ranked_starting_state_hash(
    const struct rvn_endless_ranked_slot *slot);
/* Key the leaderboard by the declared rules and resolved starting state. */
uint64_t rvn_endless_ranked_bucket_key(const struct rvn_endless_ranked_config *config,
    uint64_t starting_state_hash);
/* Create the isolated slot and set the crash lock before tick zero. */
enum rvn_endless_err rvn_endless_ranked_start(const char *save_root,
    const struct rvn_endless_ranked_config *config, struct rvn_endless_ranked_slot *out);
/* Persist the authoritative slot and advance its save sequence. */
enum rvn_endless_err rvn_endless_ranked_checkpoint(const char *save_root,
    const struct rvn_endless_ranked_slot *slot);
/* Persist a resumable slot and clear its crash lock. */
enum rvn_endless_err rvn_endless_ranked_save_exit(const char *save_root,
    const struct rvn_endless_ranked_slot *slot);
/* Commit the terminal slot, including any deaths on the final tick. */
enum rvn_endless_err rvn_endless_ranked_finish(const char *save_root,
    const struct rvn_endless_ranked_slot *slot);
/* Validate the saved run against the current challenge and acquire its crash lock. */
enum rvn_endless_err rvn_endless_ranked_resume(const char *save_root,
    const struct rvn_endless_ranked_config *config, struct rvn_endless_ranked_slot *out);
/* Read the authoritative ledger for a local run. */
enum rvn_endless_err rvn_endless_ranked_read_ledger(const char *save_root,
    uint64_t run_id, struct rvn_endless_ranked_ledger *out);
/* Verify the full terminal trace and derive the leaderboard entry. */
enum rvn_endless_err rvn_endless_ranked_verify_and_rank(const char *save_root,
    const struct rvn_endless_ranked_config *config,
    const struct rvn_endless_ranked_trace *trace, struct rvn_endless_ranked_entry *out);
/* Sort a leaderboard bucket by its objective metric and deterministic tie-breaks. */
void rvn_endless_ranked_sort_leaderboard(struct rvn_endless_ranked_entry *entries,
    size_t count);

#endif /* RVN_SIM_ENDLESS_H */
