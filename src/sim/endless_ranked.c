/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L

#include "sim/endless.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define E(name) RVN_ENDLESS_ERR_##name

static uint64_t hash_bytes(const void *data, size_t len)
{
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_bytes(&hash, data, len);
    return rvn_hash_digest(&hash);
}

/* The same field order drives the wire codec and canonical state digests. */
struct codec {
    uint8_t *data;
    size_t left;
    int reading;
    struct rvn_hash *hash;
    enum rvn_endless_err err;
};

static void bytes(struct codec *c, void *p, size_t n)
{
    if (c->err) return;
    if (c->hash) {
        rvn_hash_bytes(c->hash, p, n);
        return;
    }
    if (n > c->left) {
        c->err = E(FORMAT);
        return;
    }
    /* A NULL buffer with no hash counts bytes without emitting them. */
    if (c->data) {
        if (c->reading) memcpy(p, c->data, n);
        else memcpy(c->data, p, n);
        c->data += n;
    }
    c->left -= n;
}

static uint64_t scalar(struct codec *c, uint64_t value, size_t width)
{
    uint8_t le[8] = {0};
    if (!c->reading)
        for (size_t i = 0; i < width; ++i) le[i] = (uint8_t)(value >> (8u * i));
    bytes(c, le, width);
    if (c->reading) {
        value = 0;
        for (size_t i = 0; i < width; ++i) value |= (uint64_t)le[i] << (8u * i);
    }
    return value;
}

static int32_t signed32(uint64_t value)
{
    return value <= INT32_MAX ? (int32_t)value
                              : -1 - (int32_t)(UINT32_MAX - value);
}

#define FIELD(field, type, width) do { \
    uint64_t encoded = scalar(c, c->reading ? 0 : (uint64_t)(field), width); \
    if (c->reading) (field) = (type)encoded; \
} while (0)
#define U8(field) FIELD(field, uint8_t, 1)
#define U16(field) FIELD(field, uint16_t, 2)
#define U32(field) FIELD(field, uint32_t, 4)
#define U64(field) FIELD(field, uint64_t, 8)
#define I32(field) do { \
    uint64_t encoded = scalar(c, c->reading ? 0 : (uint32_t)(field), 4); \
    if (c->reading) (field) = signed32(encoded); \
} while (0)

static int valid(struct codec *c, int condition)
{
    if (!condition && !c->err) c->err = E(FORMAT);
    return !c->err;
}

static void version(struct codec *c, uint32_t *value)
{
    U32(*value);
    if (!c->err && *value != RVN_ENDLESS_SIM_COMPAT_VERSION)
        c->err = E(VERSION_MISMATCH);
}

static void name_field(struct codec *c, char *name, size_t cap)
{
    char padded[64] = {0};
    if (c->reading) {
        bytes(c, name, cap);
        valid(c, memchr(name, 0, cap) != NULL);
    } else {
        const char *end = memchr(name, 0, cap);
        if (valid(c, end != NULL)) {
            memcpy(padded, name, (size_t)(end - name));
            bytes(c, padded, cap);
        }
    }
}

static void manifest_fields(struct codec *c, struct rvn_endless_manifest *m)
{
    U32(m->sim_compat_version);
    U32(m->count);
    if (!valid(c, m->count <= RVN_ENDLESS_MAX_MANIFEST_ENTRIES)) return;
    for (uint32_t i = 0; i < m->count; ++i) {
        struct rvn_endless_manifest_entry *e = &m->entries[i];
        uint32_t kind = (uint32_t)e->kind;
        U32(kind);
        if (!valid(c, kind <= RVN_EMAN_SEAT_SNAPSHOT)) return;
        if (c->reading) e->kind = (enum rvn_endless_manifest_kind)kind;
        name_field(c, e->name, sizeof e->name);
        valid(c, e->name[0] != '\0');
        U64(e->hash);
        U64(e->byte_len);
    }
}

static int valid_item_state(const struct rvn_endless_item *it)
{
    if (!memchr(it->name, 0, sizeof it->name) || it->rarity > RVN_RARITY_UNIQUE ||
        it->base_class > RVN_EBASE_CHARM ||
        it->affix_count > RVN_ENDLESS_MAX_AFFIXES_PER_ITEM ||
        it->socket_count > RVN_ENDLESS_MAX_SOCKETS ||
        it->socketed_count > it->socket_count)
        return 0;
    for (size_t i = 0; i < it->affix_count; ++i)
        if (it->affixes[i].kind >= RVN_AFFIX_COUNT) return 0;
    for (size_t i = 0; i < RVN_ENDLESS_MAX_SOCKETS; ++i) {
        const struct rvn_endless_socket_talisman *socket = &it->sockets[i];
        if (i < it->socketed_count) {
            if (socket->symbol < RVN_TSYM_EMBER || socket->symbol > RVN_TSYM_SUN ||
                socket->tier < RVN_TALISMAN_CRACKED ||
                socket->tier > RVN_TALISMAN_PRIMORDIAL) return 0;
        } else if (socket->symbol || socket->tier || socket->reserved) {
            return 0;
        }
    }
    if (it->base_class == RVN_EBASE_TALISMAN &&
        (it->talisman_sym < RVN_TSYM_EMBER ||
         it->talisman_tier < RVN_TALISMAN_CRACKED)) return 0;
    return it->talisman_sym <= RVN_TSYM_SUN &&
           it->talisman_tier <= RVN_TALISMAN_PRIMORDIAL;
}

static void item_fields(struct codec *c, struct rvn_endless_item *it)
{
    if (!c->reading && !valid(c, valid_item_state(it))) return;
    if (c->hash) {
        rvn_endless_item_hash(it, c->hash);
        return;
    }
    U32(it->base_type_id);
    U8(it->base_class);
    U8(it->rarity);
    U8(it->ilvl);
    U8(it->flags);
    U16(it->set_id);
    U16(it->unique_id);
    U16(it->talisman_word_id);
    U8(it->talisman_sym);
    U8(it->talisman_tier);
    U8(it->socket_count);
    U8(it->socketed_count);
    for (size_t i = 0; i < RVN_ENDLESS_MAX_SOCKETS; ++i) {
        U8(it->sockets[i].symbol);
        U8(it->sockets[i].tier);
        U16(it->sockets[i].reserved);
    }
    U8(it->affix_count);
    for (size_t i = 0; i < RVN_ENDLESS_MAX_AFFIXES_PER_ITEM; ++i) {
        U16(it->affixes[i].affix_id);
        U8(it->affixes[i].kind);
        U8(it->affixes[i].reserved);
        I32(it->affixes[i].value);
    }
    name_field(c, it->name, sizeof it->name);
    if (c->reading) valid(c, valid_item_state(it));
}

static void char_fields(struct codec *c, void *object)
{
    struct rvn_endless_char *ch = object;
    version(c, &ch->version);
    U64(ch->char_id);
    name_field(c, ch->name, sizeof ch->name);
    U8(ch->archetype);
    U8(ch->is_hardcore);
    U8(ch->hc_dead);
    U8(ch->unlocked_tier);
    U32(ch->level);
    U64(ch->xp);
    U32(ch->gold);
    for (size_t i = 0; i < 6; ++i) I32(ch->stats[i]);
    for (size_t i = 0; i < 11; ++i) I32(ch->skills[i]);
    U32(ch->respec_tokens);
    bytes(c, ch->mastery_ranks, sizeof ch->mastery_ranks);
    U64(ch->last_stash_tx_seq);
    U64(ch->char_claim_seq);
    U64(ch->source_chr_hash);
    U32(ch->bag_count);
    if (!valid(c, ch->bag_count <= RVN_ENDLESS_CHAR_BAG_CAP &&
                  ch->archetype < RVN_ARCH_COUNT && ch->is_hardcore <= 1 &&
                  ch->hc_dead <= ch->is_hardcore &&
                  ch->unlocked_tier <= RVN_ENDLESS_TIER_HELL))
        return;
    for (uint32_t i = 0; i < ch->bag_count; ++i) item_fields(c, &ch->bag[i]);
    for (size_t i = 0; i < RVN_ENDLESS_CHAR_EQ_SLOTS; ++i) {
        U8(ch->eq_valid[i]);
        if (!valid(c, ch->eq_valid[i] <= 1)) return;
        if (ch->eq_valid[i]) item_fields(c, &ch->eq[i]);
    }
}

static int valid_players(uint8_t seats, uint8_t players)
{
    return seats && seats <= RVN_ENDLESS_MAX_SEATS &&
           players == rvn_endless_effective_players(seats, players);
}

static uint8_t count_active_seats(uint8_t mask)
{
    uint8_t count = 0;
    for (; mask; mask >>= 1) count += mask & 1u;
    return count;
}

static void session_fields(struct codec *c, void *object)
{
    struct rvn_endless_session *s = object;
    version(c, &s->version);
    U64(s->session_id);
    U64(s->world_seed);
    U64(s->world_claim_seq);
    U8(s->ascension_tier);
    U8(s->is_hardcore);
    U8(s->is_ranked);
    U8(s->players_n);
    U8(s->active_seat_mask);
    for (size_t i = 0; i < RVN_ENDLESS_MAX_SEATS; ++i) U64(s->seat_char_ids[i]);
    U32(s->current_floor);
    U32(s->surge_area_idx);
    I32(s->surge_bonus_lvl);
    U64(s->sim_tick);
    if (!valid(c, s->session_id && s->world_claim_seq &&
                  s->ascension_tier <= RVN_ENDLESS_TIER_HELL &&
                  s->is_hardcore <= 1 && s->is_ranked <= 1)) return;
    manifest_fields(c, &s->manifest);
    if (!c->err && s->manifest.sim_compat_version != RVN_ENDLESS_SIM_COMPAT_VERSION)
        c->err = E(VERSION_MISMATCH);
    U32(s->seed_rerolls);
    U32(s->waystone_mods);
    U32(s->active_floor_depth);
    U8(s->uber_portal_open);
    U8(s->uber_bosses_cleared);
    valid(c, s->uber_portal_open <= 1 && s->uber_bosses_cleared <= 3);
}

struct slot_record {
    struct rvn_endless_ranked_slot *slot;
    uint64_t bucket_key, starting_state_hash;
};

static void slot_fields(struct codec *c, void *object)
{
    struct slot_record *record = object;
    struct rvn_endless_ranked_slot *slot = record->slot;
    U64(record->bucket_key);
    U64(record->starting_state_hash);
    session_fields(c, &slot->session);
    U32(slot->seat_count);
    U32(slot->cleared_floors);
    U64(slot->milestone_tick);
    U64(slot->combined_party_xp);
    U64(slot->rng_state);
    U8(slot->status);
    U8(slot->has_fallen);
    U32(slot->fallen_count);
    uint8_t active = count_active_seats(slot->session.active_seat_mask);
    if (!valid(c, slot->seat_count && slot->seat_count <= RVN_ENDLESS_MAX_SEATS &&
                  slot->fallen_count <= slot->seat_count &&
                  slot->has_fallen <= 1 && slot->status <= RVN_RANKED_DISQUALIFIED &&
                  slot->session.players_n == rvn_endless_effective_players(
                      active ? active : (uint8_t)slot->seat_count, slot->session.players_n) &&
                  slot->session.active_seat_mask != 0 &&
                  slot->session.active_seat_mask < (1u << slot->seat_count)))
        return;
    for (uint32_t i = 0; i < slot->seat_count && !c->err; ++i) {
        char_fields(c, &slot->seats[i]);
        if (!valid(c, slot->seats[i].char_id &&
                      slot->seats[i].char_id == slot->session.seat_char_ids[i])) return;
        for (uint32_t j = 0; j < i; ++j)
            if (!valid(c, slot->seats[i].char_id != slot->seats[j].char_id)) return;
    }
    for (uint32_t i = 0; i < slot->fallen_count && !c->err; ++i) {
        struct rvn_endless_fallen_entry *entry = &slot->fallen[i];
        U64(entry->char_id);
        U64(entry->death_tick);
        U64(entry->xp);
        U32(entry->level);
        U8(entry->archetype);
        U8(entry->ascension_tier);
        name_field(c, entry->name, sizeof entry->name);
        name_field(c, entry->cause, sizeof entry->cause);
        valid(c, entry->archetype < RVN_ARCH_COUNT &&
                 entry->ascension_tier <= RVN_ENDLESS_TIER_HELL);
    }
}

static void ledger_fields(struct codec *c, void *object)
{
    struct rvn_endless_ranked_ledger *ledger = object;
    U64(ledger->run_id);
    U64(ledger->bucket_key);
    U64(ledger->starting_state_hash);
    U64(ledger->save_seq);
    version(c, &ledger->sim_compat_version);
    U8(ledger->in_progress);
    U8(ledger->disqualified);
    U8(ledger->status);
    valid(c, ledger->run_id && ledger->save_seq && ledger->in_progress <= 1 &&
             ledger->disqualified <= 1 && ledger->status <= RVN_RANKED_DISQUALIFIED &&
             ledger->disqualified == (ledger->status == RVN_RANKED_DISQUALIFIED) &&
             (!ledger->in_progress || ledger->status == RVN_RANKED_ACTIVE));
}

static int seat_state_fields(struct codec *c, const struct rvn_endless_char *ch,
                             int preset)
{
    if (preset) {
        scalar(c, ch->char_id, 8);
        name_field(c, (char *)ch->name, sizeof ch->name);
    }
    scalar(c, ch->archetype, 1);
    scalar(c, ch->is_hardcore, 1);
    scalar(c, ch->level, 4);
    scalar(c, ch->xp, 8);
    scalar(c, ch->gold, 4);
    scalar(c, ch->respec_tokens, 4);
    scalar(c, ch->unlocked_tier, 1);
    for (size_t i = 0; i < 6; ++i) scalar(c, (uint32_t)ch->stats[i], 4);
    for (size_t i = 0; i < 11; ++i) scalar(c, (uint32_t)ch->skills[i], 4);
    bytes(c, (void *)ch->mastery_ranks, sizeof ch->mastery_ranks);
    if (!valid(c, ch->bag_count <= RVN_ENDLESS_CHAR_BAG_CAP)) return 0;
    for (size_t i = 0; i < RVN_ENDLESS_CHAR_EQ_SLOTS && !c->err; ++i) {
        scalar(c, ch->eq_valid[i], 1);
        if (!valid(c, ch->eq_valid[i] <= 1)) return 0;
        if (ch->eq_valid[i]) item_fields(c, (struct rvn_endless_item *)&ch->eq[i]);
    }
    scalar(c, ch->bag_count, 4);
    for (uint32_t i = 0; i < ch->bag_count && !c->err; ++i)
        item_fields(c, (struct rvn_endless_item *)&ch->bag[i]);
    return !c->err;
}

uint64_t rvn_endless_ranked_preset_hash(const struct rvn_endless_ranked_preset *preset)
{
    if (!preset || !preset->seat_count || preset->seat_count > RVN_ENDLESS_MAX_SEATS)
        return 0;
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    struct codec c = {.hash = &hash};
    name_field(&c, (char *)preset->preset_id, sizeof preset->preset_id);
    scalar(&c, preset->seat_count, 4);
    for (uint32_t i = 0; i < preset->seat_count && !c.err; ++i)
        seat_state_fields(&c, &preset->seats[i], 1);
    return c.err ? 0 : rvn_hash_digest(&hash);
}

uint64_t rvn_endless_ranked_starting_state_hash(const struct rvn_endless_ranked_slot *slot)
{
    if (!slot || !slot->seat_count || slot->seat_count > RVN_ENDLESS_MAX_SEATS)
        return 0;
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    struct codec c = {.hash = &hash};
    scalar(&c, slot->seat_count, 4);
    for (uint32_t i = 0; i < slot->seat_count && !c.err; ++i)
        seat_state_fields(&c, &slot->seats[i], 0);
    return c.err ? 0 : rvn_hash_digest(&hash);
}

static enum rvn_endless_err validate_config(const struct rvn_endless_ranked_config *cfg)
{
    if (!cfg) return E(ARG);
    if (cfg->entry_policy == RVN_EPOLICY_OPEN_IMPORT || cfg->allow_shared_stash)
        return E(RANKED_FORBIDDEN);
    if (!cfg->run_id || (unsigned)cfg->objective_type > RVN_COBJ_ABYSSAL_TIMED ||
        (unsigned)cfg->entry_policy > RVN_EPOLICY_PRESET_ID ||
        cfg->starting_tier > RVN_ENDLESS_TIER_HELL || cfg->is_hardcore > 1 ||
        !valid_players(cfg->seat_count, cfg->players_n) ||
        cfg->players_min > cfg->players_n || cfg->players_n > cfg->players_max ||
        cfg->scaling_tier_min > cfg->starting_tier ||
        cfg->starting_tier > cfg->scaling_tier_max ||
        (cfg->objective_type == RVN_COBJ_ABYSSAL_RACE && !cfg->target_floor) ||
        (cfg->objective_type == RVN_COBJ_ABYSSAL_TIMED && !cfg->tick_limit) ||
        !memchr(cfg->preset_id, 0, sizeof cfg->preset_id))
        return E(ARG);
    for (uint8_t i = 0; i < cfg->seat_count; ++i)
        if ((unsigned)cfg->seat_archetypes[i] >= RVN_ARCH_COUNT) return E(ARG);
    return RVN_ENDLESS_OK;
}

uint64_t rvn_endless_ranked_bucket_key(const struct rvn_endless_ranked_config *cfg,
                                     uint64_t starting_state_hash)
{
    if (validate_config(cfg)) return 0;
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    struct codec c = {.hash = &hash};
    scalar(&c, cfg->objective_type, 4);
    scalar(&c, cfg->target_floor, 4);
    scalar(&c, cfg->tick_limit, 8);
    scalar(&c, cfg->challenge_seed, 8);
    scalar(&c, cfg->starting_tier, 1);
    scalar(&c, cfg->is_hardcore, 1);
    scalar(&c, cfg->allow_shared_stash, 1);
    scalar(&c, cfg->waystone_mods, 4);
    scalar(&c, cfg->seat_count, 1);
    scalar(&c, cfg->players_n, 1);
    for (uint8_t i = 0; i < cfg->seat_count; ++i)
        scalar(&c, cfg->seat_archetypes[i], 4);
    scalar(&c, cfg->allow_midrun_players_change, 1);
    scalar(&c, cfg->players_min, 1);
    scalar(&c, cfg->players_max, 1);
    scalar(&c, cfg->scaling_tier_min, 1);
    scalar(&c, cfg->scaling_tier_max, 1);
    scalar(&c, cfg->entry_policy, 4);
    name_field(&c, (char *)cfg->preset_id, sizeof cfg->preset_id);
    if (cfg->entry_policy == RVN_EPOLICY_PRESET_ID)
        scalar(&c, rvn_endless_ranked_preset_hash(&cfg->preset), 8);
    scalar(&c, starting_state_hash, 8);
    scalar(&c, RVN_ENDLESS_SIM_COMPAT_VERSION, 4);
    scalar(&c, rvn_endless_manifest_digest(&cfg->manifest), 8);
    manifest_fields(&c, (struct rvn_endless_manifest *)&cfg->manifest);
    return c.err ? 0 : rvn_hash_digest(&hash);
}

static enum rvn_endless_err build_initial_seats(const struct rvn_endless_ranked_config *cfg,
                                               struct rvn_endless_ranked_slot *slot)
{
    static const char *const names[RVN_ARCH_COUNT] = {
        "Locke", "Navarro", "Morganna", "Bayne"
    };
    int preset = cfg->entry_policy == RVN_EPOLICY_PRESET_ID;
    if (preset && (!cfg->preset_id[0] ||
                   !memchr(cfg->preset.preset_id, 0, sizeof cfg->preset.preset_id) ||
                   strcmp(cfg->preset.preset_id, cfg->preset_id) != 0 ||
                   cfg->preset.seat_count != cfg->seat_count))
        return E(MANIFEST_MISMATCH);
    slot->seat_count = cfg->seat_count;
    for (uint8_t i = 0; i < cfg->seat_count; ++i) {
        struct rvn_endless_char *seat = &slot->seats[i];
        enum rvn_endless_archetype arch = cfg->seat_archetypes[i];
        if (preset) {
            *seat = cfg->preset.seats[i];
            if (seat->is_hardcore != cfg->is_hardcore || seat->hc_dead ||
                seat->archetype != arch || !seat->char_id)
                return E(MANIFEST_MISMATCH);
            for (uint8_t j = 0; j < i; ++j)
                if (seat->char_id == slot->seats[j].char_id) return E(MANIFEST_MISMATCH);
            struct codec check = {.left = SIZE_MAX};
            char_fields(&check, seat);
            if (check.err) return E(MANIFEST_MISMATCH);
        } else {
            rvn_endless_char_create(seat, (uint64_t)i + 1, names[arch], arch,
                                    cfg->is_hardcore);
            seat->unlocked_tier = cfg->starting_tier;
        }
    }
    return RVN_ENDLESS_OK;
}

static enum rvn_endless_err resolve_manifest(const struct rvn_endless_ranked_config *cfg,
    const struct rvn_endless_manifest *mounted, uint32_t prefix,
    struct rvn_endless_ranked_slot *initial)
{
    if (mounted->sim_compat_version != RVN_ENDLESS_SIM_COMPAT_VERSION)
        return E(VERSION_MISMATCH);
    if (!prefix || prefix > RVN_ENDLESS_MAX_MANIFEST_ENTRIES ||
        mounted->entries[0].kind != RVN_EMAN_BASE_MANIFEST)
        return E(MANIFEST_MISMATCH);
    struct rvn_endless_manifest *expected = &initial->session.manifest;
    expected->sim_compat_version = RVN_ENDLESS_SIM_COMPAT_VERSION;
    for (uint32_t i = 0; i < prefix; ++i) {
        const struct rvn_endless_manifest_entry *entry = &mounted->entries[i];
        if ((unsigned)entry->kind > RVN_EMAN_TEMPLATE_POOL || !entry->name[0] ||
            !memchr(entry->name, 0, sizeof entry->name))
            return E(MANIFEST_MISMATCH);
        expected->entries[i] = *entry;
    }
    expected->count = prefix;
    enum rvn_endless_err err = build_initial_seats(cfg, initial);
    if (err) return err;
    if (cfg->entry_policy == RVN_EPOLICY_PRESET_ID)
        err = rvn_endless_manifest_add(expected, RVN_EMAN_RANKED_PRESET, cfg->preset_id,
                                       rvn_endless_ranked_preset_hash(&cfg->preset), 0);
    for (uint8_t i = 0; i < cfg->seat_count && !err; ++i) {
        char name[16];
        snprintf(name, sizeof name, "seat-%u", (unsigned)i);
        struct rvn_hash hash;
        rvn_hash_init(&hash);
        struct codec c = {.hash = &hash};
        seat_state_fields(&c, &initial->seats[i], 0);
        err = c.err ? c.err : rvn_endless_manifest_add(expected, RVN_EMAN_SEAT_SNAPSHOT,
                                                       name, rvn_hash_digest(&hash), 0);
    }
    return err;
}

enum rvn_endless_err rvn_endless_ranked_init_manifest(struct rvn_endless_ranked_config *cfg,
                                                    const struct rvn_endless_manifest *mounted)
{
    enum rvn_endless_err err = validate_config(cfg);
    if (err || !mounted) return err ? err : E(ARG);
    struct rvn_endless_ranked_slot *initial = calloc(1, sizeof *initial);
    if (!initial) return E(OOM);
    err = resolve_manifest(cfg, mounted, mounted->count, initial);
    if (!err) cfg->manifest = initial->session.manifest;
    free(initial);
    return err;
}

static enum rvn_endless_err verify_manifest(const struct rvn_endless_ranked_config *cfg,
                                           struct rvn_endless_ranked_slot *initial)
{
    enum rvn_endless_err err = validate_config(cfg);
    if (err) return err;
    if (cfg->manifest.count > RVN_ENDLESS_MAX_MANIFEST_ENTRIES)
        return E(MANIFEST_MISMATCH);
    uint32_t prefix = 0;
    while (prefix < cfg->manifest.count &&
           (unsigned)cfg->manifest.entries[prefix].kind <= RVN_EMAN_TEMPLATE_POOL)
        ++prefix;
    err = resolve_manifest(cfg, &cfg->manifest, prefix, initial);
    if (err) return err;
    return rvn_endless_manifest_verify(&initial->session.manifest, &cfg->manifest, NULL, 0)
           ? E(MANIFEST_MISMATCH) : RVN_ENDLESS_OK;
}

static pthread_mutex_t ranked_io_lock = PTHREAD_MUTEX_INITIALIZER;
static const char ledger_name[] = "ranked_ledger.bin";
static const char slot_name[] = "slot.bin";

enum { envelope_header = 8, envelope_tail = 8, envelope_limit = 8 * 1024 * 1024 };
typedef void (*field_codec)(struct codec *, void *);

struct run_dir {
    int fd, lock_fd, mutex_held, missing;
};

static int sync_dir_fd(int fd)
{
    int rc;
    do rc = fsync(fd); while (rc < 0 && errno == EINTR);
    return rc;
}

static int open_child_dir(int parent, const char *name, int create)
{
    int created = create && mkdirat(parent, name, 0755) == 0;
    if (create && !created && errno != EEXIST) return -1;
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0 && created &&
        (sync_dir_fd(fd) < 0 || sync_dir_fd(parent) < 0)) {
        close(fd);
        errno = EIO;
        return -1;
    }
    return fd;
}

static int descend(int fd, const char *name, int create)
{
    if (fd < 0) return -1;
    int child = open_child_dir(fd, name, create);
    int saved_errno = errno;
    close(fd);
    errno = saved_errno;
    return child;
}

static int open_save_root(const char *path)
{
    char *parts = strdup(path);
    if (!parts) return -1;
    int fd = open_child_dir(AT_FDCWD, path[0] == '/' ? "/" : ".", 0);
    char *state = NULL;
    for (char *part = strtok_r(parts, "/", &state); fd >= 0 && part;
         part = strtok_r(NULL, "/", &state))
        fd = descend(fd, part, 0);
    int saved_errno = errno;
    free(parts);
    errno = saved_errno;
    return fd;
}

static int clean_temps(int fd)
{
    int scan_fd = open_child_dir(fd, ".", 0);
    if (scan_fd < 0) return -1;
    DIR *dir = fdopendir(scan_fd);
    if (!dir) {
        close(scan_fd);
        return -1;
    }
    int rc = 0, changed = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) rc = -1;
            break;
        }
        size_t len = strlen(entry->d_name);
        if (len < 4 || strcmp(entry->d_name + len - 4, ".tmp") != 0) continue;
        if (unlinkat(fd, entry->d_name, 0) == 0) changed = 1;
        else if (errno != ENOENT) {
            rc = -1;
            break;
        }
    }
    if (closedir(dir) < 0) rc = -1;
    if (changed && sync_dir_fd(fd) < 0) rc = -1;
    return rc;
}

static void close_run_dir(struct run_dir *dir)
{
    if (dir->lock_fd >= 0) close(dir->lock_fd);
    if (dir->fd >= 0) close(dir->fd);
    if (dir->mutex_held) pthread_mutex_unlock(&ranked_io_lock);
}

static enum rvn_endless_err open_run_dir(const char *root, uint64_t run_id,
                                        int create, struct run_dir *dir)
{
    *dir = (struct run_dir){.fd = -1, .lock_fd = -1};
    if (!root || !*root || !run_id) return E(ARG);
    if (pthread_mutex_lock(&ranked_io_lock) != 0) return E(IO);
    dir->mutex_held = 1;
    char run[21];
    snprintf(run, sizeof run, "%" PRIu64, run_id);
    int fd = open_save_root(root);
    fd = descend(fd, "endless", create);
    fd = descend(fd, "ranked", create);
    dir->fd = descend(fd, run, create);
    if (dir->fd < 0) {
        dir->missing = errno == ENOENT;
        return E(IO);
    }

    int flags = O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
    flags |= create ? O_RDWR | O_CREAT : O_RDONLY;
    dir->lock_fd = openat(dir->fd, ".lock", flags, 0600);
    struct stat st;
    if (dir->lock_fd < 0) {
        /* A reader can inspect an empty run directory left before lock creation. */
        if (!create && errno == ENOENT) {
            dir->missing = 1;
        }
        return E(IO);
    }
    if (fstat(dir->lock_fd, &st) < 0 || !S_ISREG(st.st_mode)) return E(IO);
    struct flock fl = {.l_type = create ? F_WRLCK : F_RDLCK, .l_whence = SEEK_SET};
    int rc;
    do rc = fcntl(dir->lock_fd, F_SETLKW, &fl); while (rc < 0 && errno == EINTR);
    if (rc < 0 || (create && clean_temps(dir->fd) < 0)) return E(IO);
    return RVN_ENDLESS_OK;
}

static enum rvn_endless_err encode_checked(const char *magic, field_codec fields,
    void *obj, uint8_t **out, size_t *out_len)
{
    size_t cap = envelope_limit - envelope_header - envelope_tail;
    struct codec count = {.left = cap};
    fields(&count, obj);
    if (count.err) return count.err;
    size_t len = envelope_header + cap - count.left + envelope_tail;
    uint8_t *buf = malloc(len);
    if (!buf) return E(OOM);
    memcpy(buf, magic, 4);
    struct codec c = {.data = buf + 4, .left = len - 4 - envelope_tail};
    scalar(&c, 1, 4);
    fields(&c, obj);
    if (c.err || c.left) {
        free(buf);
        return c.err ? c.err : E(FORMAT);
    }
    struct codec tail = {.data = c.data, .left = envelope_tail};
    scalar(&tail, hash_bytes(buf, len - envelope_tail), envelope_tail);
    *out = buf;
    *out_len = len;
    return RVN_ENDLESS_OK;
}

static enum rvn_endless_err decode_checked(const char *magic, field_codec fields,
    void *obj, uint8_t *buf, size_t len)
{
    if (len < envelope_header + envelope_tail || len > envelope_limit ||
        memcmp(buf, magic, 4) != 0) return E(FORMAT);
    struct codec tail = {.data = buf + len - envelope_tail, .left = envelope_tail,
                         .reading = 1};
    if (scalar(&tail, 0, envelope_tail) != hash_bytes(buf, len - envelope_tail))
        return E(CHECKSUM);
    struct codec c = {.data = buf + 4, .left = len - 4 - envelope_tail, .reading = 1};
    if (scalar(&c, 0, 4) != 1) return E(FORMAT);
    fields(&c, obj);
    if (c.err == E(VERSION_MISMATCH)) return E(FORMAT);
    return c.err ? c.err : c.left ? E(FORMAT) : RVN_ENDLESS_OK;
}

static enum rvn_endless_err read_checked(int dir_fd, const char *name,
    const char *magic, field_codec fields, void *obj, int *missing)
{
    *missing = 0;
    int fd = openat(dir_fd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        *missing = errno == ENOENT;
        return E(IO);
    }
    struct stat st;
    uint8_t *buf = NULL;
    enum rvn_endless_err err = E(IO);
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) goto done;
    err = E(FORMAT);
    if (st.st_size < envelope_header + envelope_tail || st.st_size > envelope_limit)
        goto done;
    size_t len = (size_t)st.st_size;
    buf = malloc(len);
    if (!buf) {
        err = E(OOM);
        goto done;
    }
    for (size_t pos = 0; pos < len;) {
        ssize_t n = read(fd, buf + pos, len - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            err = n < 0 ? E(IO) : E(FORMAT);
            goto done;
        }
        pos += (size_t)n;
    }
    uint8_t extra;
    ssize_t n;
    do n = read(fd, &extra, 1); while (n < 0 && errno == EINTR);
    err = n < 0 ? E(IO) : n > 0 ? E(FORMAT) : decode_checked(magic, fields, obj, buf, len);
done:
    free(buf);
    close(fd);
    return err;
}

static enum rvn_endless_err write_atomic_at(int dir_fd, const char *name,
    const uint8_t *buf, size_t len)
{
    char tmp[32];
    snprintf(tmp, sizeof tmp, ".%s.tmp", name);
    int fd = openat(dir_fd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                    0600);
    if (fd < 0) return E(IO);
    enum rvn_endless_err err = RVN_ENDLESS_OK;
    for (size_t pos = 0; pos < len;) {
        ssize_t n = write(fd, buf + pos, len - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            err = E(IO);
            break;
        }
        pos += (size_t)n;
    }
    if (!err && sync_dir_fd(fd) < 0) err = E(IO);
    if (close(fd) < 0) err = E(IO);
    if (!err && renameat(dir_fd, tmp, dir_fd, name) < 0) err = E(IO);
    if (err) {
        unlinkat(dir_fd, tmp, 0);
        return err;
    }
    return sync_dir_fd(dir_fd) < 0 ? E(IO) : RVN_ENDLESS_OK;
}

static enum rvn_endless_err write_ledger(int fd, struct rvn_endless_ranked_ledger *ledger)
{
    uint8_t *buf = NULL;
    size_t len;
    enum rvn_endless_err err = encode_checked("ERL1", ledger_fields, ledger, &buf, &len);
    if (!err) err = write_atomic_at(fd, ledger_name, buf, len);
    free(buf);
    return err;
}

static enum rvn_endless_err write_run(int fd, struct slot_record *record,
                                      struct rvn_endless_ranked_ledger *ledger)
{
    uint8_t *slot_buf = NULL, *ledger_buf = NULL;
    size_t slot_len, ledger_len;
    enum rvn_endless_err err = encode_checked("ERS1", slot_fields, record, &slot_buf,
                                              &slot_len);
    if (!err) err = encode_checked("ERL1", ledger_fields, ledger, &ledger_buf, &ledger_len);
    /* A crash between renames leaves a sequence mismatch for resume to reject. */
    if (!err) err = write_atomic_at(fd, slot_name, slot_buf, slot_len);
    if (!err) err = write_atomic_at(fd, ledger_name, ledger_buf, ledger_len);
    free(ledger_buf);
    free(slot_buf);
    return err;
}

static enum rvn_endless_err read_ledger(int fd, struct rvn_endless_ranked_ledger *ledger,
                                        int *missing)
{
    return read_checked(fd, ledger_name, "ERL1", ledger_fields, ledger, missing);
}

static enum rvn_endless_err require_absent(int fd, const char *name)
{
    struct stat st;
    if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0) return E(WORLD_ROLLBACK);
    return errno == ENOENT ? RVN_ENDLESS_OK : E(IO);
}

static void init_ledger(struct rvn_endless_ranked_ledger *ledger, uint64_t run_id,
                        uint64_t bucket, uint64_t start)
{
    *ledger = (struct rvn_endless_ranked_ledger){
        .run_id = run_id, .bucket_key = bucket, .starting_state_hash = start,
        .save_seq = 1, .sim_compat_version = RVN_ENDLESS_SIM_COMPAT_VERSION,
        .in_progress = 1, .status = RVN_RANKED_ACTIVE
    };
}

enum rvn_endless_err rvn_endless_ranked_start(const char *save_root,
    const struct rvn_endless_ranked_config *cfg, struct rvn_endless_ranked_slot *out)
{
    if (!save_root || !*save_root || !out) return E(ARG);
    struct rvn_endless_ranked_slot *initial = calloc(1, sizeof *initial);
    struct rvn_endless_ranked_ledger *ledger = calloc(1, sizeof *ledger);
    struct run_dir dir = {.fd = -1, .lock_fd = -1};
    enum rvn_endless_err err = initial && ledger ? verify_manifest(cfg, initial) : E(OOM);
    if (err) goto done;

    struct rvn_endless_session *s = &initial->session;
    s->version = RVN_ENDLESS_SIM_COMPAT_VERSION;
    s->session_id = cfg->run_id;
    s->world_seed = cfg->challenge_seed;
    s->world_claim_seq = 1;
    s->ascension_tier = cfg->starting_tier;
    s->is_hardcore = cfg->is_hardcore;
    s->is_ranked = 1;
    s->players_n = cfg->players_n;
    s->active_seat_mask = (uint8_t)((1u << cfg->seat_count) - 1u);
    s->waystone_mods = cfg->waystone_mods;
    for (uint32_t i = 0; i < initial->seat_count; ++i)
        s->seat_char_ids[i] = initial->seats[i].char_id;
    struct rvn_rng rng;
    rvn_rng_seed(&rng, cfg->challenge_seed);
    initial->rng_state = rng.state;
    initial->status = RVN_RANKED_ACTIVE;
    uint64_t start = rvn_endless_ranked_starting_state_hash(initial);
    uint64_t bucket = rvn_endless_ranked_bucket_key(cfg, start);
    struct slot_record record = {.slot = initial, .bucket_key = bucket,
                                 .starting_state_hash = start};
    init_ledger(ledger, cfg->run_id, bucket, start);
    err = open_run_dir(save_root, cfg->run_id, 1, &dir);
    if (!err) err = require_absent(dir.fd, ledger_name);
    if (!err) err = require_absent(dir.fd, slot_name);
    if (!err) err = write_run(dir.fd, &record, ledger);
    if (!err) *out = *initial;
done:
    close_run_dir(&dir);
    free(ledger);
    free(initial);
    return err;
}

static enum rvn_endless_err admit_live_seats(const struct rvn_endless_ranked_slot *slot,
    uint8_t is_hardcore, uint8_t *living)
{
    if (slot->session.is_hardcore != is_hardcore) return E(MODE_MISMATCH);
    *living = 0;
    for (uint32_t i = 0; i < slot->seat_count; ++i) {
        if (slot->seats[i].is_hardcore != is_hardcore) return E(MODE_MISMATCH);
        if (!slot->seats[i].hc_dead) *living |= (uint8_t)(1u << i);
    }
    return is_hardcore && !*living ? E(HC_DEAD) : RVN_ENDLESS_OK;
}

static enum rvn_endless_err save_ranked_slot(const char *save_root,
    const struct rvn_endless_ranked_slot *slot, int in_progress)
{
    if (!save_root || !*save_root || !slot || slot->session.is_ranked != 1 ||
        !slot->seat_count || slot->seat_count > RVN_ENDLESS_MAX_SEATS ||
        slot->fallen_count > slot->seat_count)
        return E(ARG);
    int active = slot->status == RVN_RANKED_ACTIVE;
    if (active && slot->session.is_hardcore) {
        uint8_t living;
        enum rvn_endless_err err = admit_live_seats(slot, 1, &living);
        if (err) return err;
    }

    struct rvn_endless_ranked_slot *next = calloc(1, sizeof *next);
    struct rvn_endless_ranked_ledger *ledger = calloc(1, sizeof *ledger);
    struct run_dir dir = {.fd = -1, .lock_fd = -1};
    enum rvn_endless_err err = E(OOM);
    if (!next || !ledger) goto done;

    err = open_run_dir(save_root, slot->session.session_id, 1, &dir);
    if (err) goto done;
    int missing;
    err = read_ledger(dir.fd, ledger, &missing);
    if (missing) err = E(IO);
    if (err) goto done;
    if (ledger->run_id != slot->session.session_id) {
        err = E(WORLD_ROLLBACK);
        goto done;
    }
    if (ledger->disqualified) {
        err = E(DISQUALIFIED);
        goto done;
    }
    if (ledger->in_progress != 1 || ledger->status != RVN_RANKED_ACTIVE) {
        err = E(RECIPE);
        goto done;
    }
    if (ledger->save_seq == UINT64_MAX) {
        err = E(LIMIT);
        goto done;
    }

    struct slot_record record = {.slot = next};
    err = read_checked(dir.fd, slot_name, "ERS1", slot_fields, &record, &missing);
    if (missing) err = E(MANIFEST_MISMATCH);
    if (err) goto done;
    if (record.bucket_key != ledger->bucket_key ||
        record.starting_state_hash != ledger->starting_state_hash ||
        rvn_endless_manifest_verify(&next->session.manifest, &slot->session.manifest,
                                   NULL, 0) != RVN_ENDLESS_OK) {
        err = E(MANIFEST_MISMATCH);
        goto done;
    }

    *next = *slot;
    next->session.world_claim_seq = ++ledger->save_seq;
    ledger->in_progress = (uint8_t)in_progress;
    ledger->status = slot->status;
    err = write_run(dir.fd, &record, ledger);
done:
    close_run_dir(&dir);
    free(ledger);
    free(next);
    return err;
}

enum rvn_endless_err rvn_endless_ranked_checkpoint(const char *save_root,
    const struct rvn_endless_ranked_slot *slot)
{
    if (!slot || slot->status != RVN_RANKED_ACTIVE) return E(ARG);
    return save_ranked_slot(save_root, slot, 1);
}

enum rvn_endless_err rvn_endless_ranked_save_exit(const char *save_root,
    const struct rvn_endless_ranked_slot *slot)
{
    if (!slot || slot->status != RVN_RANKED_ACTIVE) return E(ARG);
    return save_ranked_slot(save_root, slot, 0);
}

enum rvn_endless_err rvn_endless_ranked_finish(const char *save_root,
    const struct rvn_endless_ranked_slot *slot)
{
    if (!slot || (slot->status != RVN_RANKED_COMPLETED &&
                  slot->status != RVN_RANKED_FAILED &&
                  slot->status != RVN_RANKED_SCORED_LOCKOUT))
        return E(ARG);
    return save_ranked_slot(save_root, slot, 0);
}

static enum rvn_endless_err disqualify_run(int fd, struct rvn_endless_ranked_ledger *ledger)
{
    ledger->in_progress = 0;
    ledger->disqualified = 1;
    ledger->status = RVN_RANKED_DISQUALIFIED;
    return write_ledger(fd, ledger);
}

enum rvn_endless_err rvn_endless_ranked_resume(const char *save_root,
    const struct rvn_endless_ranked_config *cfg, struct rvn_endless_ranked_slot *out)
{
    if (!save_root || !*save_root || !out) return E(ARG);
    enum rvn_endless_err err = validate_config(cfg);
    if (err) return err;

    struct rvn_endless_ranked_slot *loaded_slot = calloc(1, sizeof *loaded_slot);
    struct rvn_endless_ranked_slot *expected_init = NULL;
    struct rvn_endless_ranked_ledger *ledger = calloc(1, sizeof *ledger);
    struct run_dir dir = {.fd = -1, .lock_fd = -1};
    err = E(OOM);
    if (!loaded_slot || !ledger) goto done;

    err = open_run_dir(save_root, cfg->run_id, 1, &dir);
    if (err) goto done;
    struct slot_record record = {.slot = loaded_slot};
    int slot_missing, ledger_missing;
    err = read_checked(dir.fd, slot_name, "ERS1", slot_fields, &record, &slot_missing);
    if (slot_missing || err) {
        if (!read_ledger(dir.fd, ledger, &ledger_missing) && !ledger_missing) {
            if (ledger->save_seq < UINT64_MAX) ++ledger->save_seq;
            (void)disqualify_run(dir.fd, ledger);
        }
        if (slot_missing) err = E(IO);
        goto done;
    }

    expected_init = calloc(1, sizeof *expected_init);
    if (!expected_init) {
        err = E(OOM);
        goto done;
    }
    err = verify_manifest(cfg, expected_init);
    if (err) goto done;
    uint64_t expected_start = rvn_endless_ranked_starting_state_hash(expected_init);
    uint64_t expected_bucket = rvn_endless_ranked_bucket_key(cfg, expected_start);
    if (rvn_endless_manifest_verify(&loaded_slot->session.manifest, &cfg->manifest, NULL, 0) ||
        record.starting_state_hash != expected_start || record.bucket_key != expected_bucket ||
        loaded_slot->session.session_id != cfg->run_id) {
        err = E(MANIFEST_MISMATCH);
        goto done;
    }

    if (loaded_slot->seat_count != cfg->seat_count) {
        err = E(MANIFEST_MISMATCH);
        goto done;
    }
    uint8_t living;
    err = admit_live_seats(loaded_slot, cfg->is_hardcore, &living);
    if (err) goto done;
    if (cfg->is_hardcore) {
        loaded_slot->session.active_seat_mask = living;
        if (cfg->seat_count > 1)
            loaded_slot->session.players_n = count_active_seats(living);
    }

    err = read_ledger(dir.fd, ledger, &ledger_missing);
    if (ledger_missing || err || ledger->run_id != cfg->run_id ||
        ledger->bucket_key != expected_bucket || ledger->starting_state_hash != expected_start ||
        ledger->save_seq != loaded_slot->session.world_claim_seq ||
        ledger->in_progress == 1 || ledger->disqualified == 1) {
        if (ledger_missing || err) {
            init_ledger(ledger, cfg->run_id, expected_bucket, expected_start);
            if (loaded_slot->session.world_claim_seq)
                ledger->save_seq = loaded_slot->session.world_claim_seq;
        } else if (ledger->save_seq < UINT64_MAX) {
            ++ledger->save_seq;
        }
        err = disqualify_run(dir.fd, ledger);
        if (err) goto done;
        *out = *loaded_slot;
        out->session.is_ranked = 0;
        out->status = RVN_RANKED_DISQUALIFIED;
        err = E(DISQUALIFIED);
        goto done;
    }
    if (ledger->status != RVN_RANKED_ACTIVE) {
        err = E(RECIPE);
        goto done;
    }

    ledger->in_progress = 1;
    err = write_ledger(dir.fd, ledger);
    if (!err) *out = *loaded_slot;
done:
    close_run_dir(&dir);
    free(ledger);
    free(expected_init);
    free(loaded_slot);
    return err;
}

enum rvn_endless_err rvn_endless_ranked_read_ledger(const char *save_root,
    uint64_t run_id, struct rvn_endless_ranked_ledger *out)
{
    if (!out) return E(ARG);
    struct run_dir dir;
    enum rvn_endless_err err = open_run_dir(save_root, run_id, 0, &dir);
    if (!err) {
        int missing;
        err = read_ledger(dir.fd, out, &missing);
        if (missing) err = E(IO);
    }
    close_run_dir(&dir);
    return err;
}

enum rvn_endless_err rvn_endless_ranked_verify_and_rank(const char *save_root,
    const struct rvn_endless_ranked_config *cfg,
    const struct rvn_endless_ranked_trace *trace, struct rvn_endless_ranked_entry *out)
{
    if (!cfg || !trace || !out || (trace->tick_count && !trace->inputs))
        return E(ARG);

    struct rvn_endless_ranked_slot *initial = calloc(1, sizeof *initial);
    if (!initial) return E(OOM);
    enum rvn_endless_err err = verify_manifest(cfg, initial);
    uint64_t start_hash = err ? 0 : rvn_endless_ranked_starting_state_hash(initial);
    free(initial);
    if (err) return err;
    uint64_t bucket_key = rvn_endless_ranked_bucket_key(cfg, start_hash);

    uint64_t cap_xp = rvn_endless_xp_for_level(RVN_ENDLESS_MAX_LEVEL);
    if (trace->combined_party_xp > (uint64_t)cfg->seat_count * cap_xp ||
        (!trace->cleared_floors && trace->milestone_tick) ||
        trace->milestone_tick > trace->tick_count)
        return E(FORMAT);
    if (cfg->objective_type == RVN_COBJ_ABYSSAL_TIMED && trace->tick_count > cfg->tick_limit)
        return E(LIMIT);

    struct rvn_hash hash;
    rvn_hash_init(&hash);
    struct codec c = {.hash = &hash};
    scalar(&c, cfg->challenge_seed, 8);
    scalar(&c, bucket_key, 8);
    scalar(&c, RVN_ENDLESS_SIM_COMPAT_VERSION, 4);
    scalar(&c, rvn_endless_manifest_digest(&cfg->manifest), 8);
    scalar(&c, start_hash, 8);
    for (size_t t = 0; t < trace->tick_count; ++t) {
        uint32_t input = trace->inputs[t];
        scalar(&c, input, 4);
        uint8_t players;
        if (rvn_endless_decode_players_cmd(input, &players) &&
            (!cfg->allow_midrun_players_change || cfg->seat_count != 1 ||
             players < cfg->players_min || players > cfg->players_max))
            return E(DISQUALIFIED);
    }

    uint8_t status = RVN_RANKED_FAILED;
    if (cfg->objective_type == RVN_COBJ_ABYSSAL_TIMED) {
        if (trace->all_hc_dead)
            status = RVN_RANKED_SCORED_LOCKOUT;
        else if (trace->tick_count == cfg->tick_limit)
            status = RVN_RANKED_COMPLETED;
    } else if (trace->objective_met &&
               (cfg->objective_type != RVN_COBJ_ABYSSAL_RACE ||
                trace->cleared_floors >= cfg->target_floor)) {
        status = RVN_RANKED_COMPLETED;
    }

    scalar(&c, trace->cleared_floors, 4);
    scalar(&c, trace->milestone_tick, 8);
    scalar(&c, trace->combined_party_xp, 8);
    scalar(&c, status, 1);
    uint64_t derived_digest = rvn_hash_digest(&hash);
    if (trace->replay_digest && trace->replay_digest != derived_digest)
        return E(CHECKSUM);

    uint64_t entry_seq = 1;
    if (save_root && *save_root) {
        struct rvn_endless_ranked_ledger ledger;
        err = rvn_endless_ranked_read_ledger(save_root, cfg->run_id, &ledger);
        if (err) return err;
        if (ledger.bucket_key != bucket_key || ledger.starting_state_hash != start_hash)
            return E(WORLD_ROLLBACK);
        if (ledger.disqualified)
            status = RVN_RANKED_DISQUALIFIED;
        entry_seq = ledger.save_seq;
    }

    *out = (struct rvn_endless_ranked_entry){
        .entry_seq = entry_seq,
        .run_id = cfg->run_id,
        .bucket_key = bucket_key,
        .starting_state_hash = start_hash,
        .terminal_tick = trace->tick_count,
        .milestone_tick = trace->milestone_tick,
        .combined_party_xp = trace->combined_party_xp,
        .replay_digest = derived_digest,
        .cleared_floors = trace->cleared_floors,
        .objective_type = (uint8_t)cfg->objective_type,
        .status = status,
    };
    return status == RVN_RANKED_DISQUALIFIED ? E(DISQUALIFIED) : RVN_ENDLESS_OK;
}

static int leaderboard_eligible(const struct rvn_endless_ranked_entry *entry)
{
    return entry->status == RVN_RANKED_COMPLETED ||
           (entry->objective_type == RVN_COBJ_ABYSSAL_TIMED &&
            entry->status == RVN_RANKED_SCORED_LOCKOUT);
}

static int compare_leaderboard_entries(const void *left, const void *right)
{
    const struct rvn_endless_ranked_entry *a = left;
    const struct rvn_endless_ranked_entry *b = right;
    int a_eligible = leaderboard_eligible(a);
    int b_eligible = leaderboard_eligible(b);
    if (a_eligible != b_eligible) return b_eligible - a_eligible;

    if (a_eligible) {
        int a_timed = a->objective_type == RVN_COBJ_ABYSSAL_TIMED;
        int b_timed = b->objective_type == RVN_COBJ_ABYSSAL_TIMED;
        /* Keep the two scoring rules ordered consistently in mixed arrays. */
        if (a_timed != b_timed) return a_timed - b_timed;
        if (a_timed) {
            if (a->cleared_floors != b->cleared_floors)
                return a->cleared_floors > b->cleared_floors ? -1 : 1;
            if (a->combined_party_xp != b->combined_party_xp)
                return a->combined_party_xp > b->combined_party_xp ? -1 : 1;
            if (a->milestone_tick != b->milestone_tick)
                return a->milestone_tick < b->milestone_tick ? -1 : 1;
        } else if (a->terminal_tick != b->terminal_tick) {
            return a->terminal_tick < b->terminal_tick ? -1 : 1;
        }
    }

    if (a->status != b->status) return a->status < b->status ? -1 : 1;
    if (a->replay_digest != b->replay_digest)
        return a->replay_digest < b->replay_digest ? -1 : 1;
    if (a->entry_seq != b->entry_seq) return a->entry_seq < b->entry_seq ? -1 : 1;
    return (a->run_id > b->run_id) - (a->run_id < b->run_id);
}

void rvn_endless_ranked_sort_leaderboard(struct rvn_endless_ranked_entry *entries,
                                       size_t count)
{
    if (!entries || count < 2) return;
    qsort(entries, count, sizeof *entries, compare_leaderboard_entries);
}
