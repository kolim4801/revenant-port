/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L

#include "sim/endless_internal.h"
#include "sim/mp.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define E(name) RVN_ENDLESS_ERR_##name

const char *rvn_endless_strerror(enum rvn_endless_err err)
{
    static const char *const messages[] = {
        "success", "invalid argument", "endless ruleset disabled",
        "endless module missing or unreadable", "I/O error", "invalid format",
        "checksum mismatch", "out of memory", "limit exceeded", "version mismatch",
        "manifest entry mismatch", "manifest entries reordered",
        "manifest entry missing", "extra manifest entry", "stale stash sequence",
        "world claim rollback", "hardcore mode mismatch", "forbidden in ranked mode",
        "hardcore character is dead", "inventory full", "insufficient resources",
        "invalid recipe", "transaction journal published (pending recovery)",
        "ascension tier locked", "floor stitcher failed", "uber circuit invalid",
        "ranked run disqualified"
    };
    return (unsigned)err < sizeof messages / sizeof messages[0]
        ? messages[err] : "unknown Endless error";
}

static enum rvn_endless_err diagnostic(enum rvn_endless_err err,
                                      char *diag, size_t cap, const char *name)
{
    if (diag && cap) {
        if (name)
            snprintf(diag, cap, "%s: %.64s", rvn_endless_strerror(err), name);
        else
            snprintf(diag, cap, "%s", rvn_endless_strerror(err));
    }
    return err;
}

static uint64_t hash_bytes(const void *data, size_t len)
{
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_bytes(&hash, data, len);
    return rvn_hash_digest(&hash);
}

static int compare_module_paths(const void *a, const void *b)
{
    const struct rvn_vfs_entry_info *left = a, *right = b;
    return strcmp(left->path, right->path);
}

static enum rvn_endless_err hash_module(const struct rvn_vfs *vfs, uint64_t *digest)
{
    struct rvn_vfs_entry_info *entries;
    size_t count;
    enum rvn_vfs_err status = rvn_vfs_list(vfs, "", &entries, &count);
    if (status != RVN_VFS_OK)
        return status == RVN_VFS_ERR_OOM ? E(OOM) : E(FORMAT);
    if (count > 1) qsort(entries, count, sizeof *entries, compare_module_paths);

    struct rvn_hash hash;
    rvn_hash_init(&hash);
    for (size_t i = 0; i < count; ++i) {
        uint8_t *bytes;
        size_t len;
        status = rvn_vfs_read(vfs, entries[i].path, RVN_VFS_HARD_MAX_READ,
                              &bytes, &len);
        if (status != RVN_VFS_OK) break;
        rvn_hash_bytes(&hash, entries[i].path, strlen(entries[i].path) + 1);
        rvn_hash_u64(&hash, len);
        rvn_hash_bytes(&hash, bytes, len);
        free(bytes);
    }
    free(entries);
    if (status != RVN_VFS_OK)
        return status == RVN_VFS_ERR_OOM ? E(OOM) : E(FORMAT);
    *digest = rvn_hash_digest(&hash);
    return RVN_ENDLESS_OK;
}

static enum rvn_endless_err load_module(const char *path, uint64_t *digest)
{
    if (!path || !*path) return E(MODULE_MISSING);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT || errno == ENOTDIR || errno == EACCES)
            return E(MODULE_MISSING);
        if (errno == ELOOP) return E(FORMAT);
        if (errno == ENOMEM) return E(OOM);
        return E(IO);
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return E(FORMAT);
    }

    /* Mount the checked inode through the live descriptor. */
    char pinned[64];
    snprintf(pinned, sizeof pinned, "/proc/self/fd/%d", fd);
    struct rvn_vfs vfs;
    rvn_vfs_init(&vfs);
    enum rvn_vfs_err status = rvn_vfs_mount_zip(&vfs, pinned);
    close(fd);

    uint8_t *def = NULL;
    size_t len;
    if (status == RVN_VFS_OK)
        status = rvn_vfs_read(&vfs, "endless.def", RVN_VFS_HARD_MAX_READ, &def, &len);
    enum rvn_endless_err err = status == RVN_VFS_ERR_OOM ? E(OOM) : E(FORMAT);
    if (status == RVN_VFS_OK && len) {
        struct rvn_endless_loot_db db;
        rvn_endless_loot_db_init(&db);
        enum rvn_endless_err parsed = rvn_endless_loot_db_load_buf(&db, def, len);
        if (parsed == RVN_ENDLESS_OK && db.affix_count == 0 && db.set_count == 0 &&
            db.unique_count == 0 && db.talisman_word_count == 0)
            parsed = E(FORMAT);
        rvn_endless_loot_db_free(&db);
        if (parsed == E(OOM)) err = parsed;
        if (parsed == RVN_ENDLESS_OK) err = hash_module(&vfs, digest);
    }
    free(def);
    rvn_vfs_destroy(&vfs);
    return err;
}

enum rvn_endless_err rvn_endless_gate_check(int ruleset_toggle,
    const char *endless_rvm_path, struct rvn_endless_gate_result *out)
{
    if (!out) return E(ARG);
    memset(out, 0, sizeof *out);
    enum rvn_endless_err err = ruleset_toggle
        ? load_module(endless_rvm_path, &out->module_hash) : E(DISABLED);
    out->active = err == RVN_ENDLESS_OK;
    return diagnostic(err, out->diag, sizeof out->diag,
                      err == E(FORMAT) ? "endless archive or endless.def" : NULL);
}

void rvn_endless_manifest_init(struct rvn_endless_manifest *m)
{
    if (!m) return;
    memset(m, 0, sizeof *m);
    m->sim_compat_version = RVN_ENDLESS_SIM_COMPAT_VERSION;
}

enum rvn_endless_err rvn_endless_manifest_add(struct rvn_endless_manifest *m,
    enum rvn_endless_manifest_kind kind, const char *name, uint64_t hash,
    uint64_t byte_len)
{
    if (!m || !name || !*name || (unsigned)kind > RVN_EMAN_SEAT_SNAPSHOT)
        return E(ARG);
    if (m->count >= RVN_ENDLESS_MAX_MANIFEST_ENTRIES) return E(LIMIT);
    size_t len = strlen(name);
    if (len >= sizeof m->entries[0].name) return E(LIMIT);
    struct rvn_endless_manifest_entry *entry = &m->entries[m->count++];
    *entry = (struct rvn_endless_manifest_entry){.kind = kind, .hash = hash,
                                                .byte_len = byte_len};
    memcpy(entry->name, name, len);
    return RVN_ENDLESS_OK;
}

enum rvn_endless_err rvn_endless_manifest_add_vfs_file(
    struct rvn_endless_manifest *m, enum rvn_endless_manifest_kind kind,
    const struct rvn_vfs *vfs, const char *rel_path)
{
    if (!m || !vfs || !rel_path || !*rel_path ||
        (unsigned)kind > RVN_EMAN_SEAT_SNAPSHOT) return E(ARG);
    if (m->count >= RVN_ENDLESS_MAX_MANIFEST_ENTRIES ||
        strlen(rel_path) >= sizeof m->entries[0].name) return E(LIMIT);
    uint8_t *data;
    size_t len;
    switch (rvn_vfs_read(vfs, rel_path, RVN_VFS_HARD_MAX_READ, &data, &len)) {
    case RVN_VFS_OK: break;
    case RVN_VFS_ERR_OOM: return E(OOM);
    case RVN_VFS_ERR_LIMIT: return E(LIMIT);
    case RVN_VFS_ERR_FORMAT: return E(FORMAT);
    default: return E(IO);
    }
    enum rvn_endless_err err = rvn_endless_manifest_add(
        m, kind, rel_path, hash_bytes(data, len), len);
    free(data);
    return err;
}

static int same_entry(const struct rvn_endless_manifest_entry *a,
                      const struct rvn_endless_manifest_entry *b, int full)
{
    return a->kind == b->kind && strncmp(a->name, b->name, sizeof a->name) == 0 &&
           (!full || (a->hash == b->hash && a->byte_len == b->byte_len));
}

enum rvn_endless_err rvn_endless_manifest_verify(
    const struct rvn_endless_manifest *expected,
    const struct rvn_endless_manifest *actual, char *diag, size_t diag_cap)
{
    enum rvn_endless_err err = RVN_ENDLESS_OK;
    if (!expected || !actual) err = E(ARG);
    else if (expected->sim_compat_version != actual->sim_compat_version)
        err = E(VERSION_MISMATCH);
    else if (expected->count > RVN_ENDLESS_MAX_MANIFEST_ENTRIES ||
             actual->count > RVN_ENDLESS_MAX_MANIFEST_ENTRIES) err = E(LIMIT);
    if (err != RVN_ENDLESS_OK) return diagnostic(err, diag, diag_cap, NULL);

    uint32_t first = 0;
    while (first < expected->count && first < actual->count &&
           same_entry(&expected->entries[first], &actual->entries[first], 1))
        ++first;
    if (first == expected->count && first == actual->count)
        return diagnostic(RVN_ENDLESS_OK, diag, diag_cap, NULL);
    uint8_t used[RVN_ENDLESS_MAX_MANIFEST_ENTRIES] = {0};
    for (uint32_t i = 0; i < expected->count; ++i) {
        uint32_t j = 0;
        while (j < actual->count &&
               (used[j] || !same_entry(&expected->entries[i], &actual->entries[j], 0)))
            ++j;
        if (j == actual->count)
            return diagnostic(E(MANIFEST_MISSING), diag, diag_cap, expected->entries[i].name);
        used[j] = 1;
    }
    for (uint32_t i = 0; i < actual->count; ++i) {
        if (!used[i])
            return diagnostic(E(MANIFEST_EXTRA), diag, diag_cap, actual->entries[i].name);
    }
    memset(used, 0, sizeof used);
    for (uint32_t i = 0; i < expected->count; ++i) {
        uint32_t j = 0;
        while (j < actual->count &&
               (used[j] || !same_entry(&expected->entries[i], &actual->entries[j], 1)))
            ++j;
        if (j == actual->count)
            return diagnostic(E(MANIFEST_MISMATCH), diag, diag_cap, expected->entries[i].name);
        used[j] = 1;
    }
    return diagnostic(E(MANIFEST_REORDERED), diag, diag_cap, NULL);
}

void rvn_endless_char_create(struct rvn_endless_char *ch, uint64_t char_id,
    const char *name, enum rvn_endless_archetype arch, int is_hardcore)
{
    static const int32_t stats[RVN_ARCH_COUNT][6] = {
        {14, 12, 12, 12, 10, 12}, {11, 12, 14, 13, 10, 12},
        {10, 11, 12, 12, 15, 12}, {13, 15, 10, 11, 11, 12}
    };
    if (!ch) return;
    if ((unsigned)arch >= RVN_ARCH_COUNT) arch = RVN_ARCH_LOCKE;
    memset(ch, 0, sizeof *ch);
    ch->version = RVN_ENDLESS_SIM_COMPAT_VERSION;
    ch->char_id = char_id;
    if (name) snprintf(ch->name, sizeof ch->name, "%s", name);
    ch->archetype = (uint8_t)arch;
    ch->is_hardcore = is_hardcore != 0;
    ch->unlocked_tier = RVN_ENDLESS_TIER_NORMAL;
    ch->level = 1;
    memcpy(ch->stats, stats[arch], sizeof ch->stats);
}

enum rvn_endless_err rvn_endless_char_import_vanilla_chr(
    const struct rvn_chr *chr, uint64_t char_id, struct rvn_endless_char *out)
{
    if (!chr || !out) return E(ARG);
    struct rvn_mp_char mp;
    if (rvn_mp_char_from_chr(&mp, chr) != 0) return E(FORMAT);
    enum rvn_endless_archetype arch = RVN_ARCH_LOCKE;
    if (strcmp(mp.archetype, "Navarro") == 0) arch = RVN_ARCH_NAVARRO;
    if (strcmp(mp.archetype, "Morganna") == 0) arch = RVN_ARCH_MORGANNA;
    if (strcmp(mp.archetype, "Bayne") == 0) arch = RVN_ARCH_BAYNE;
    uint64_t total = 0;
    for (uint32_t i = 0; i < mp.item_count; ++i) total += mp.items[i].amount;
    if (total > RVN_ENDLESS_CHAR_BAG_CAP) return E(NO_SPACE);
    rvn_endless_char_create(out, char_id, mp.name, arch, 0);
    out->source_chr_hash = mp.chr_source_hash;
    out->level = mp.level;
    out->xp = mp.exp;
    out->gold = mp.gold;
    const int32_t stats[] = {mp.strn, mp.cons, mp.agil, mp.rflx, mp.mind, mp.luck};
    memcpy(out->stats, stats, sizeof stats);
    for (uint32_t i = 0; i < mp.item_count; ++i) {
        for (uint32_t n = 0; n < mp.items[i].amount; ++n) {
            struct rvn_endless_item *it = &out->bag[out->bag_count++];
            it->base_type_id = mp.items[i].type_id;
            it->rarity = RVN_RARITY_NORMAL;
            switch (mp.items[i].class_id) {
            case 1: case 19: it->base_class = RVN_EBASE_WEAPON; break;
            case 2: it->base_class = RVN_EBASE_ARMOR; break;
            default: break;
            }
        }
    }
    return RVN_ENDLESS_OK;
}

enum rvn_endless_err rvn_endless_stash_init(struct rvn_endless_stash *st,
                                          int is_hardcore)
{
    if (!st) return E(ARG);
    struct rvn_endless_item *items = calloc(RVN_ENDLESS_STASH_CAP, sizeof *items);
    if (!items) return E(OOM);
    memset(st, 0, sizeof *st);
    st->items = items;
    st->version = RVN_ENDLESS_SIM_COMPAT_VERSION;
    st->is_hardcore = is_hardcore != 0;
    return RVN_ENDLESS_OK;
}

void rvn_endless_stash_free(struct rvn_endless_stash *st)
{
    if (!st) return;
    free(st->items);
    memset(st, 0, sizeof *st);
}

void rvn_endless_session_init(struct rvn_endless_session *s, uint64_t session_id,
    uint64_t world_seed, enum rvn_endless_tier tier, int is_hardcore, int is_ranked)
{
    if (!s) return;
    memset(s, 0, sizeof *s);
    s->version = RVN_ENDLESS_SIM_COMPAT_VERSION;
    s->session_id = session_id;
    s->world_seed = world_seed;
    s->ascension_tier = (uint8_t)tier;
    s->is_hardcore = is_hardcore != 0;
    s->is_ranked = is_ranked != 0;
    s->players_n = 1;
    rvn_endless_manifest_init(&s->manifest);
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

uint64_t rvn_endless_item_digest(const struct rvn_endless_item *it)
{
    if (!it || !valid_item_state(it)) return 0;
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_endless_item_hash(it, &hash);
    return rvn_hash_digest(&hash);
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

static void stash_fields(struct codec *c, void *object)
{
    struct rvn_endless_stash *st = object;
    version(c, &st->version);
    U8(st->is_hardcore);
    U64(st->stash_tx_seq);
    U32(st->gold);
    U32(st->item_count);
    if (!valid(c, st->is_hardcore <= 1 && st->item_count <= RVN_ENDLESS_STASH_CAP &&
                  (st->items || !st->item_count))) return;
    for (uint32_t i = 0; i < st->item_count; ++i) item_fields(c, &st->items[i]);
}

static uint8_t active_seat_count(uint8_t mask)
{
    uint8_t seats = 0;
    for (size_t i = 0; i < RVN_ENDLESS_MAX_SEATS; ++i)
        if (mask & (1u << i)) ++seats;
    return seats;
}

static int valid_session_players(uint8_t mask, uint8_t players_n)
{
    if (mask == 0 || mask >= (1u << RVN_ENDLESS_MAX_SEATS)) return 0;
    uint8_t seats = active_seat_count(mask);
    return seats == 1 ? players_n >= 1 && players_n <= 8 : players_n == seats;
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
    if (!valid(c, valid_session_players(s->active_seat_mask, s->players_n) &&
                  s->ascension_tier <= RVN_ENDLESS_TIER_HELL &&
                  s->is_hardcore <= 1 && s->is_ranked <= 1)) return;
    for (size_t i = 0; i < RVN_ENDLESS_MAX_SEATS; ++i) {
        if (!(s->active_seat_mask & (1u << i))) continue;
        for (size_t j = 0; j < i; ++j)
            if ((s->active_seat_mask & (1u << j)) &&
                !valid(c, s->seat_char_ids[i] != s->seat_char_ids[j])) return;
    }
    manifest_fields(c, &s->manifest);
    if (!c->err && s->manifest.sim_compat_version != RVN_ENDLESS_SIM_COMPAT_VERSION)
        c->err = E(VERSION_MISMATCH);
    if (c->err) return;
    if (c->reading && c->left == 0) {
        s->seed_rerolls = s->waystone_mods = s->active_floor_depth = 0;
        s->uber_portal_open = s->uber_bosses_cleared = 0;
        return;
    }
    U32(s->seed_rerolls);
    U32(s->waystone_mods);
    U32(s->active_floor_depth);
    U8(s->uber_portal_open);
    U8(s->uber_bosses_cleared);
    valid(c, s->uber_portal_open <= 1 && s->uber_bosses_cleared <= 3);
}

struct stash_ledger {
    uint8_t is_hardcore;
    uint64_t seq;
    uint32_t count;
    struct rvn_endless_stash_char_seq entries[RVN_ENDLESS_STASH_LEDGER_MAX_CHARS];
};

static void stash_ledger_fields(struct codec *c, void *object)
{
    struct stash_ledger *ledger = object;
    U8(ledger->is_hardcore);
    valid(c, ledger->is_hardcore <= 1);
    U64(ledger->seq);
    U32(ledger->count);
    if (!valid(c, ledger->count <= RVN_ENDLESS_STASH_LEDGER_MAX_CHARS)) return;
    for (uint32_t i = 0; i < ledger->count; ++i) {
        U64(ledger->entries[i].char_id);
        U64(ledger->entries[i].last_stash_tx_seq);
        if (!valid(c, ledger->entries[i].last_stash_tx_seq <= ledger->seq)) return;
        for (uint32_t j = 0; j < i; ++j)
            if (!valid(c, ledger->entries[j].char_id != ledger->entries[i].char_id))
                return;
    }
}

struct world_ledger {
    uint64_t id, seq;
    uint64_t world_seed, manifest_digest;
    uint8_t is_hardcore, is_ranked;
    uint8_t ascension_tier;
    uint32_t seed_rerolls;
    uint8_t uber_portal_open, uber_bosses_cleared;
};

static void world_ledger_fields(struct codec *c, void *object)
{
    struct world_ledger *ledger = object;
    U64(ledger->id);
    U64(ledger->seq);
    U64(ledger->world_seed);
    U64(ledger->manifest_digest);
    U8(ledger->is_hardcore);
    U8(ledger->is_ranked);
    valid(c, ledger->is_hardcore <= 1 && ledger->is_ranked <= 1);
    U8(ledger->ascension_tier);
    valid(c, ledger->ascension_tier <= RVN_ENDLESS_TIER_HELL);
    /* Preserve the original wire form when the extension is all zero. */
    if (c->reading ? c->left != 0 : ledger->seed_rerolls ||
        ledger->uber_portal_open || ledger->uber_bosses_cleared) {
        U32(ledger->seed_rerolls);
        U8(ledger->uber_portal_open);
        U8(ledger->uber_bosses_cleared);
        valid(c, ledger->uber_portal_open <= 1 && ledger->uber_bosses_cleared <= 3);
    } else if (c->reading) {
        ledger->seed_rerolls = 0;
        ledger->uber_portal_open = ledger->uber_bosses_cleared = 0;
    }
}

struct char_ledger {
    uint64_t char_id;
    uint64_t last_claim_seq;
    uint8_t hc_dead;
    uint8_t is_hardcore;
};

static void char_ledger_fields(struct codec *c, void *object)
{
    struct char_ledger *ledger = object;
    U64(ledger->char_id);
    U64(ledger->last_claim_seq);
    U8(ledger->hc_dead);
    U8(ledger->is_hardcore);
    valid(c, ledger->is_hardcore <= 1 && ledger->hc_dead <= ledger->is_hardcore);
}

struct fallen_ledger {
    uint64_t seq;
    uint32_t count;
    struct rvn_endless_fallen_entry *entries;
};

static void fallen_fields(struct codec *c, void *object)
{
    struct fallen_ledger *ledger = object;
    U64(ledger->seq);
    U32(ledger->count);
    uint64_t expected_count = ledger->seq < RVN_ENDLESS_FALLEN_CAP
        ? ledger->seq : RVN_ENDLESS_FALLEN_CAP;
    if (!valid(c, ledger->count && ledger->entries &&
                  ledger->count == expected_count)) return;
    for (uint32_t i = 0; i < ledger->count && !c->err; ++i) {
        struct rvn_endless_fallen_entry *entry = &ledger->entries[i];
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

#undef FIELD
#undef U8
#undef U16
#undef U32
#undef U64
#undef I32

typedef void (*field_codec)(struct codec *, void *);

static uint64_t state_digest(const void *object, field_codec fields)
{
    if (!object) return 0;
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    struct codec c = {.hash = &hash};
    fields(&c, (void *)object);
    return c.err ? 0 : rvn_hash_digest(&hash);
}

static void manifest_digest_fields(struct codec *c, void *object)
{
    manifest_fields(c, object);
}

uint64_t rvn_endless_manifest_digest(const struct rvn_endless_manifest *m)
{
    return state_digest(m, manifest_digest_fields);
}

uint64_t rvn_endless_char_digest(const struct rvn_endless_char *ch)
{
    return state_digest(ch, char_fields);
}

uint64_t rvn_endless_stash_digest(const struct rvn_endless_stash *st)
{
    return state_digest(st, stash_fields);
}

uint64_t rvn_endless_session_digest(const struct rvn_endless_session *s)
{
    return state_digest(s, session_fields);
}

static pthread_mutex_t endless_io_lock = PTHREAD_MUTEX_INITIALIZER;

enum {
    envelope_header = 12,
    envelope_checksum = 8,
    envelope_overhead = envelope_header + envelope_checksum,
    envelope_limit = 8u * 1024u * 1024u
};

struct io_dirs {
    int mutex_held, root_fd, endless_fd, chr_fd, session_fd, ledgers_fd, lock_fd, writable;
};

static int sync_dir_fd(int dir_fd)
{
    int rc;
    do {
        rc = fsync(dir_fd);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

static enum rvn_endless_err open_dir_nofollow(int parent_fd, const char *name,
    int create, int optional_when_ro, int *out_fd)
{
    int created = 0;
    if (create) {
        created = mkdirat(parent_fd, name, 0700) == 0;
        if (!created && errno != EEXIST) return E(IO);
    }
    *out_fd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (*out_fd < 0 && !(optional_when_ro && errno == ENOENT)) return E(IO);
    if ((create && sync_dir_fd(parent_fd) != 0) ||
        (created && sync_dir_fd(*out_fd) != 0)) {
        if (*out_fd >= 0) close(*out_fd);
        *out_fd = -1;
        return E(IO);
    }
    return RVN_ENDLESS_OK;
}

static enum rvn_endless_err open_record_dirs(struct io_dirs *d, int create)
{
    enum rvn_endless_err err = RVN_ENDLESS_OK;
    if (d->chr_fd < 0)
        err = open_dir_nofollow(d->endless_fd, "endless_chr", create, !create, &d->chr_fd);
    if (!err && d->session_fd < 0)
        err = open_dir_nofollow(d->endless_fd, "endless_session", create, !create,
                               &d->session_fd);
    if (!err && d->ledgers_fd < 0)
        err = open_dir_nofollow(d->endless_fd, "ledgers", create, !create, &d->ledgers_fd);
    return err;
}

static void release_io_dirs(struct io_dirs *d)
{
    int *fds[] = {&d->lock_fd, &d->chr_fd, &d->session_fd, &d->ledgers_fd,
                  &d->endless_fd, &d->root_fd};
    for (size_t i = 0; i < sizeof fds / sizeof fds[0]; ++i) {
        if (*fds[i] >= 0) close(*fds[i]);
        *fds[i] = -1;
    }
    d->writable = 0;
    if (d->mutex_held) {
        d->mutex_held = 0;
        pthread_mutex_unlock(&endless_io_lock);
    }
}

static enum rvn_endless_err prepare_atomic_at(int dir_fd, const uint8_t *buf,
                                             size_t len, char tmp[40])
{
    static uint64_t seq; /* Protected by endless_io_lock. */
    int fd;
    do {
        int n = snprintf(tmp, 40, ".tmp.%ld.%016" PRIx64, (long)getpid(), ++seq);
        if (n < 0 || n >= 40) return E(IO);
        fd = openat(dir_fd, tmp, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC,
                    0600);
    } while (fd < 0 && errno == EEXIST);
    if (fd < 0) return E(IO);

    enum rvn_endless_err err = RVN_ENDLESS_OK;
    while (len) {
        ssize_t written = write(fd, buf, len);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            err = E(IO);
            break;
        }
        buf += written;
        len -= (size_t)written;
    }
    if (!err) {
        int synced;
        do {
            synced = fsync(fd);
        } while (synced < 0 && errno == EINTR);
        if (synced < 0) err = E(IO);
    }
    if (close(fd) < 0) err = E(IO);
    if (err) unlinkat(dir_fd, tmp, 0);
    return err;
}

static enum rvn_endless_err publish_atomic_at(int dir_fd, const char *tmp,
                                             const char *name, int *renamed)
{
    if (renameat(dir_fd, tmp, dir_fd, name) < 0) return E(IO);
    *renamed = 1;
    return sync_dir_fd(dir_fd) == 0 ? RVN_ENDLESS_OK : E(IO);
}

static enum rvn_endless_err write_atomic_at(int dir_fd, const char *name,
    const uint8_t *buf, size_t len, int *renamed)
{
    char tmp[40];
    *renamed = 0;
    enum rvn_endless_err err = prepare_atomic_at(dir_fd, buf, len, tmp);
    if (!err) {
        err = publish_atomic_at(dir_fd, tmp, name, renamed);
        if (!*renamed) unlinkat(dir_fd, tmp, 0);
    }
    return err;
}

static enum rvn_endless_err encode_checked(const char *magic, field_codec fields,
                                          const void *obj, uint8_t **out,
                                          size_t *out_len)
{
    size_t max_payload = envelope_limit - envelope_overhead;
    struct codec count = {.left = max_payload};
    fields(&count, (void *)obj);
    if (count.err) return count.err;

    size_t payload = max_payload - count.left;
    size_t len = envelope_overhead + payload;
    uint8_t *buf = malloc(len);
    if (!buf) return E(OOM);

    memcpy(buf, magic, 4);
    struct codec header = {.data = buf + 4, .left = envelope_header - 4};
    scalar(&header, 1u, 4);
    scalar(&header, payload, 4);
    struct codec body = {.data = buf + envelope_header, .left = payload};
    fields(&body, (void *)obj);
    if (body.err || body.left) {
        free(buf);
        return body.err ? body.err : E(FORMAT);
    }
    struct codec tail = {.data = body.data, .left = envelope_checksum};
    scalar(&tail, hash_bytes(buf, len - envelope_checksum), envelope_checksum);
    *out = buf;
    *out_len = len;
    return RVN_ENDLESS_OK;
}

static enum rvn_endless_err read_file_at(int dir_fd, const char *name, size_t max_len,
                                        uint8_t **out, size_t *out_len, int *missing)
{
    if (missing) *missing = dir_fd < 0;
    if (dir_fd < 0) return E(IO);

    int fd = openat(dir_fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (missing) *missing = errno == ENOENT;
        return E(IO);
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return E(IO);
    }
    if (st.st_size < envelope_overhead || (uintmax_t)st.st_size > max_len) {
        close(fd);
        return E(FORMAT);
    }
    size_t size = (size_t)st.st_size;
    uint8_t *buf = malloc(size);
    enum rvn_endless_err err = buf ? RVN_ENDLESS_OK : E(OOM);
    for (size_t offset = 0; !err && offset < size;) {
        ssize_t got = read(fd, buf + offset, size - offset);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) err = E(IO);
        else offset += (size_t)got;
    }
    if (!err) {
        uint8_t extra;
        ssize_t got;
        do {
            got = read(fd, &extra, 1);
        } while (got < 0 && errno == EINTR);
        if (got != 0) err = got < 0 ? E(IO) : E(FORMAT);
    }
    if (close(fd) < 0 && !err) err = E(IO);
    if (err) {
        free(buf);
        return err;
    }
    *out = buf;
    *out_len = size;
    return RVN_ENDLESS_OK;
}

static enum rvn_endless_err decode_checked_mem(uint8_t *buf, size_t size,
    const char *magic, field_codec fields, void *obj)
{
    if (size < envelope_overhead || size > envelope_limit) return E(FORMAT);
    size_t data_len = size - envelope_checksum;
    struct codec tail = {
        .data = buf + data_len, .left = envelope_checksum, .reading = 1
    };
    struct codec header = {
        .data = buf + 4, .left = envelope_header - 4, .reading = 1
    };
    uint64_t fmt_ver = scalar(&header, 0, 4);
    uint64_t payload_len = scalar(&header, 0, 4);
    if (scalar(&tail, 0, envelope_checksum) != hash_bytes(buf, data_len))
        return E(CHECKSUM);
    if (memcmp(buf, magic, 4) != 0) return E(FORMAT);
    if (fmt_ver != 1u) return E(VERSION_MISMATCH);
    if (payload_len != data_len - envelope_header) return E(FORMAT);
    struct codec body = {
        .data = header.data, .left = (size_t)payload_len, .reading = 1
    };
    fields(&body, obj);
    return !body.err && body.left ? E(FORMAT) : body.err;
}

static enum rvn_endless_err read_checked(int dir_fd, const char *name, const char *magic,
                                        field_codec fields, void *obj, int *missing)
{
    uint8_t *buf;
    size_t size;
    enum rvn_endless_err err = read_file_at(dir_fd, name, envelope_limit, &buf, &size,
                                           missing);
    if (err) return err;
    err = decode_checked_mem(buf, size, magic, fields, obj);
    free(buf);
    return err;
}

enum record_kind {
    RECORD_CHAR, RECORD_STASH, RECORD_STASH_LEDGER, RECORD_SESSION,
    RECORD_WORLD_LEDGER, RECORD_CHAR_LEDGER, RECORD_FALLEN
};

static const struct {
    const char *magic;
    field_codec fields;
    size_t object_size;
} record_codecs[] = {
    [RECORD_CHAR] = {"ECH1", char_fields, sizeof(struct rvn_endless_char)},
    [RECORD_STASH] = {"EST1", stash_fields, sizeof(struct rvn_endless_stash)},
    [RECORD_STASH_LEDGER] = {"ESL1", stash_ledger_fields, sizeof(struct stash_ledger)},
    [RECORD_SESSION] = {"ESE1", session_fields, sizeof(struct rvn_endless_session)},
    [RECORD_WORLD_LEDGER] = {"EWL1", world_ledger_fields, sizeof(struct world_ledger)},
    [RECORD_CHAR_LEDGER] = {"ECL1", char_ledger_fields, sizeof(struct char_ledger)},
    [RECORD_FALLEN] = {"EHF1", fallen_fields, sizeof(struct fallen_ledger)}
};

static int record_location(const struct io_dirs *d, enum record_kind kind,
                           uint64_t key, int *out_dir_fd, char name[48])
{
    int n = -1;
    const char *mode = key ? "hc" : "sc";
    switch (kind) {
    case RECORD_CHAR:
        *out_dir_fd = d->chr_fd;
        n = snprintf(name, 48, "%016" PRIx64 ".echr", key);
        break;
    case RECORD_STASH:
        *out_dir_fd = d->endless_fd;
        n = snprintf(name, 48, "endless_stash_%s.estash", mode);
        break;
    case RECORD_STASH_LEDGER:
        *out_dir_fd = d->ledgers_fd;
        n = snprintf(name, 48, "stash_%s.ledger", mode);
        break;
    case RECORD_SESSION:
        *out_dir_fd = d->session_fd;
        n = snprintf(name, 48, "%016" PRIx64 ".eses", key);
        break;
    case RECORD_WORLD_LEDGER:
        *out_dir_fd = d->ledgers_fd;
        n = snprintf(name, 48, "session_%016" PRIx64 ".ledger", key);
        break;
    case RECORD_CHAR_LEDGER:
        *out_dir_fd = d->ledgers_fd;
        n = snprintf(name, 48, "char_%016" PRIx64 ".ledger", key);
        break;
    case RECORD_FALLEN:
        if (key != 0) return 0;
        *out_dir_fd = d->ledgers_fd;
        n = snprintf(name, 48, "hall_of_fallen.bin");
        break;
    }
    return n >= 0 && n < 48;
}

static enum rvn_endless_err read_record(const struct io_dirs *d, enum record_kind kind,
                                       uint64_t key, void *obj, int *missing)
{
    char name[48];
    int dir_fd;
    if (missing) *missing = 0;
    if (!record_location(d, kind, key, &dir_fd, name)) return E(IO);
    return read_checked(dir_fd, name, record_codecs[kind].magic, record_codecs[kind].fields,
                        obj, missing);
}

static enum rvn_endless_err require_record_absent(const struct io_dirs *d,
    enum record_kind kind, uint64_t key, enum rvn_endless_err present_err)
{
    char name[48];
    int dir_fd;
    struct stat st;
    if (!record_location(d, kind, key, &dir_fd, name)) return E(IO);
    if (dir_fd < 0) return RVN_ENDLESS_OK;
    if (fstatat(dir_fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0) return present_err;
    return errno == ENOENT ? RVN_ENDLESS_OK : E(IO);
}

struct record_write {
    enum record_kind kind;
    uint64_t key;
    const void *obj;
    uint8_t *blob;
    size_t len;
};

enum { journal_entry_header = 16 };
enum { journal_limit = 64u * 1024u * 1024u };
enum { journal_max_entries = 16u };

static const char journal_name[] = "tx_journal.bin";

static enum rvn_endless_err remove_journal(int ledgers_fd)
{
    if (unlinkat(ledgers_fd, journal_name, 0) != 0) return E(IO);
    return sync_dir_fd(ledgers_fd) == 0 ? RVN_ENDLESS_OK : E(IO);
}

static struct rvn_endless_stash_char_seq *stash_entry(struct stash_ledger *ledger,
                                                      uint64_t char_id)
{
    for (uint32_t i = 0; i < ledger->count; ++i)
        if (ledger->entries[i].char_id == char_id) return &ledger->entries[i];
    return NULL;
}

static int world_ledger_identity_matches(const struct world_ledger *ledger,
                                         const struct rvn_endless_session *s)
{
    return ledger->id == s->session_id && ledger->seq == s->world_claim_seq &&
           ledger->world_seed == s->world_seed &&
           ledger->seed_rerolls == s->seed_rerolls &&
           ledger->ascension_tier == s->ascension_tier &&
           ledger->is_hardcore == s->is_hardcore && ledger->is_ranked == s->is_ranked &&
           ledger->manifest_digest == rvn_endless_manifest_digest(&s->manifest);
}

static int world_ledger_matches(const struct world_ledger *ledger,
                                const struct rvn_endless_session *s)
{
    return world_ledger_identity_matches(ledger, s) &&
           ledger->uber_portal_open == s->uber_portal_open &&
           ledger->uber_bosses_cleared == s->uber_bosses_cleared;
}

static int valid_uber_advance(const struct world_ledger *old, uint8_t open, uint8_t cleared)
{
    if (open > 1 || cleared > RVN_ENDLESS_UBER_ARENAS) return 0;
    if (old->uber_portal_open) {
        if (!open)
            return old->uber_bosses_cleared == RVN_ENDLESS_UBER_ARENAS &&
                   cleared == RVN_ENDLESS_UBER_ARENAS;
        return cleared == old->uber_bosses_cleared ||
               cleared == old->uber_bosses_cleared + 1;
    }
    if (open)
        return (old->uber_bosses_cleared == 0 ||
                old->uber_bosses_cleared == RVN_ENDLESS_UBER_ARENAS) &&
               cleared == 0;
    return cleared == old->uber_bosses_cleared;
}

static int session_has_char(const struct rvn_endless_session *s, uint64_t char_id)
{
    for (size_t i = 0; i < RVN_ENDLESS_MAX_SEATS; ++i)
        if ((s->active_seat_mask & (1u << i)) && s->seat_char_ids[i] == char_id)
            return 1;
    return 0;
}

struct journal_entry {
    enum record_kind kind;
    uint64_t key;
    uint8_t *blob;
    size_t len;
    void *obj;
};

static enum rvn_endless_err alloc_journal_object(struct journal_entry *entry);
static void free_journal_object(struct journal_entry *entry);
static enum rvn_endless_err validate_char(const struct rvn_endless_char *ch);
static int stale_char(const struct rvn_endless_char *ch,
                      const struct stash_ledger *ledger,
                      const struct rvn_endless_stash_char_seq *entry);
static enum rvn_endless_err read_stash_ledger(const struct io_dirs *d, uint8_t mode,
                                             struct stash_ledger *ledger,
                                             int require_ledger);

static uint64_t record_identity(enum record_kind kind, const void *obj)
{
    switch (kind) {
    case RECORD_CHAR: return ((const struct rvn_endless_char *)obj)->char_id;
    case RECORD_STASH: return ((const struct rvn_endless_stash *)obj)->is_hardcore;
    case RECORD_STASH_LEDGER: return ((const struct stash_ledger *)obj)->is_hardcore;
    case RECORD_SESSION: return ((const struct rvn_endless_session *)obj)->session_id;
    case RECORD_WORLD_LEDGER: return ((const struct world_ledger *)obj)->id;
    case RECORD_CHAR_LEDGER: return ((const struct char_ledger *)obj)->char_id;
    case RECORD_FALLEN: return 0;
    }
    return 0;
}

static int valid_stash_advance(struct stash_ledger *old, struct stash_ledger *next,
                               const struct rvn_endless_char *transfer)
{
    uint32_t expected_count = old->count;
    if (transfer) {
        const struct rvn_endless_stash_char_seq *after = stash_entry(next, transfer->char_id);
        if (!after || after->last_stash_tx_seq != next->seq) return 0;
        if (!stash_entry(old, transfer->char_id)) ++expected_count;
    }
    if (next->count != expected_count) return 0;
    for (uint32_t i = 0; i < old->count; ++i) {
        const struct rvn_endless_stash_char_seq *prior = &old->entries[i];
        if (transfer && prior->char_id == transfer->char_id) continue;
        const struct rvn_endless_stash_char_seq *after = stash_entry(next, prior->char_id);
        if (!after || after->last_stash_tx_seq != prior->last_stash_tx_seq) return 0;
    }
    return 1;
}

static int fallen_entry_matches(const struct rvn_endless_fallen_entry *a,
                                const struct rvn_endless_fallen_entry *b)
{
    return a->char_id == b->char_id && a->death_tick == b->death_tick &&
           a->xp == b->xp && a->level == b->level && a->archetype == b->archetype &&
           a->ascension_tier == b->ascension_tier && strcmp(a->name, b->name) == 0 &&
           strcmp(a->cause, b->cause) == 0;
}

static int valid_fallen_advance(const struct fallen_ledger *old,
                                const struct fallen_ledger *next)
{
    uint32_t skip = old->count == RVN_ENDLESS_FALLEN_CAP;
    if (next->count != old->count - skip + 1u) return 0;
    for (uint32_t i = skip; i < old->count; ++i)
        if (!fallen_entry_matches(&old->entries[i], &next->entries[i - skip]))
            return 0;
    return 1;
}

static enum rvn_endless_err check_journal_ledger(const struct io_dirs *d,
    const struct journal_entry *entry, const struct rvn_endless_char *transfer)
{
    enum record_kind kind = entry->kind;
    if (kind != RECORD_WORLD_LEDGER && kind != RECORD_STASH_LEDGER &&
        kind != RECORD_CHAR_LEDGER && kind != RECORD_FALLEN)
        return RVN_ENDLESS_OK;

    struct journal_entry old_entry = {.kind = kind};
    enum rvn_endless_err err = alloc_journal_object(&old_entry);
    if (err) {
        free_journal_object(&old_entry);
        return err;
    }
    void *existing = old_entry.obj;
    int missing;
    err = read_record(d, kind, entry->key, existing, &missing);
    enum rvn_endless_err rollback = kind == RECORD_STASH_LEDGER
        ? E(STALE_STASH_SEQ) : E(WORLD_ROLLBACK);
    if (missing) err = RVN_ENDLESS_OK;
    if (!err && !missing && record_identity(kind, existing) != entry->key)
        err = rollback;

    uint64_t old_seq = 0, next_seq = 0;
    if (!err && kind == RECORD_WORLD_LEDGER) {
        const struct world_ledger *old = existing, *next = entry->obj;
        old_seq = old->seq;
        next_seq = next->seq;
        if (!missing && (old->is_hardcore != next->is_hardcore ||
            old->world_seed != next->world_seed || old->is_ranked != next->is_ranked ||
            old->seed_rerolls != next->seed_rerolls ||
            old->ascension_tier != next->ascension_tier ||
            old->manifest_digest != next->manifest_digest ||
            !valid_uber_advance(old, next->uber_portal_open, next->uber_bosses_cleared)))
            err = rollback;
    } else if (!err && kind == RECORD_STASH_LEDGER) {
        struct stash_ledger *old = existing;
        struct stash_ledger *next = entry->obj;
        old_seq = old->seq;
        next_seq = next->seq;
        if ((missing || next_seq != old_seq) && !valid_stash_advance(old, next, transfer))
            err = rollback;
    } else if (!err && kind == RECORD_FALLEN) {
        const struct fallen_ledger *old = existing, *next = entry->obj;
        old_seq = old->seq;
        next_seq = next->seq;
        if (next_seq != old_seq && !valid_fallen_advance(old, next)) err = rollback;
    } else if (!err) {
        const struct char_ledger *old = existing, *next = entry->obj;
        old_seq = old->last_claim_seq;
        next_seq = next->last_claim_seq;
        if (!missing && old->hc_dead && (!next->hc_dead || next_seq != old_seq))
            err = E(HC_DEAD);
        else if (!missing && old->is_hardcore != next->is_hardcore)
            err = rollback;
    }

    if (!err && missing) {
        if (next_seq != (kind == RECORD_WORLD_LEDGER ? 0u : 1u)) err = rollback;
    } else if (!err && next_seq == old_seq) {
        uint8_t *blob = NULL;
        size_t len;
        err = encode_checked(record_codecs[kind].magic, record_codecs[kind].fields,
                             existing, &blob, &len);
        if (!err && (len != entry->len || memcmp(blob, entry->blob, len) != 0))
            err = rollback;
        free(blob);
    } else if (!err && (old_seq == UINT64_MAX || next_seq != old_seq + 1)) {
        err = rollback;
    }
    free_journal_object(&old_entry);
    return err;
}

static int valid_journal_shape(const struct journal_entry *entries, size_t count,
    struct stash_ledger **stash, const struct rvn_endless_char **transfer)
{
    size_t kinds[RECORD_FALLEN + 1] = {0};
    const struct rvn_endless_stash *st = NULL;
    struct stash_ledger *sl = NULL;
    const struct rvn_endless_session *ses = NULL;
    const struct world_ledger *wl = NULL;
    const struct fallen_ledger *fallen = NULL;
    for (size_t i = 0; i < count; ++i) {
        ++kinds[entries[i].kind];
        switch (entries[i].kind) {
        case RECORD_STASH: st = entries[i].obj; break;
        case RECORD_STASH_LEDGER: sl = entries[i].obj; break;
        case RECORD_SESSION: ses = entries[i].obj; break;
        case RECORD_WORLD_LEDGER: wl = entries[i].obj; break;
        case RECORD_FALLEN: fallen = entries[i].obj; break;
        case RECORD_CHAR:
        case RECORD_CHAR_LEDGER: break;
        }
    }
    size_t chars = kinds[RECORD_CHAR];
    if (chars != kinds[RECORD_CHAR_LEDGER]) return 0;
    if (kinds[RECORD_FALLEN] > 1) return 0;
    if (fallen && (st || sl || !chars || chars > RVN_ENDLESS_MAX_SEATS ||
                   (ses && !ses->is_hardcore)))
        return 0;
    if (st || sl) {
        if (kinds[RECORD_STASH] != 1 || kinds[RECORD_STASH_LEDGER] != 1 ||
            ses || wl || chars > 1 || st->is_hardcore != sl->is_hardcore ||
            st->stash_tx_seq != sl->seq)
            return 0;
    } else if (ses || wl) {
        if (kinds[RECORD_SESSION] != 1 || kinds[RECORD_WORLD_LEDGER] != 1 ||
            ses->is_ranked != 0 ||
            chars > RVN_ENDLESS_MAX_SEATS || (ses->world_claim_seq == 0 && chars != 0) ||
            !world_ledger_matches(wl, ses))
            return 0;
    } else if (!fallen && chars != 1) {
        return 0;
    }
    size_t dead = 0;
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].kind != RECORD_CHAR) continue;
        const struct rvn_endless_char *ch = entries[i].obj;
        const struct char_ledger *cl = NULL;
        for (size_t j = 0; j < count; ++j) {
            if (entries[j].kind == RECORD_CHAR_LEDGER && entries[j].key == ch->char_id) {
                cl = entries[j].obj;
                break;
            }
        }
        if (!cl || ch->char_claim_seq != cl->last_claim_seq ||
            ch->is_hardcore != cl->is_hardcore || ch->hc_dead != cl->hc_dead)
            return 0;
        if (sl) {
            if (ch->hc_dead || ch->is_hardcore != sl->is_hardcore) return 0;
            *transfer = ch;
        }
        if (fallen && !ch->is_hardcore) return 0;
        if (fallen && ch->hc_dead) {
            const struct rvn_endless_fallen_entry *last =
                &fallen->entries[fallen->count - 1u];
            if (ch->char_id != last->char_id || ch->archetype != last->archetype ||
                ch->level != last->level || ch->xp != last->xp ||
                strcmp(ch->name, last->name) != 0 ||
                (ses && (session_has_char(ses, ch->char_id) ||
                         ses->ascension_tier != last->ascension_tier)))
                return 0;
            ++dead;
        } else if (ses && (ch->hc_dead || ch->is_hardcore != ses->is_hardcore ||
                    !session_has_char(ses, ch->char_id)))
            return 0;
    }
    *stash = sl;
    return !fallen || dead == 1;
}

static enum rvn_endless_err check_journal_char_stash(const struct io_dirs *d,
    const struct rvn_endless_char *ch, struct stash_ledger *stash)
{
    struct stash_ledger *disk_sl = NULL;
    enum rvn_endless_err err = RVN_ENDLESS_OK;
    if (!stash) {
        disk_sl = calloc(1, sizeof *disk_sl);
        if (!disk_sl) return E(OOM);
        err = read_stash_ledger(d, ch->is_hardcore, disk_sl, ch->last_stash_tx_seq > 0);
    }
    struct stash_ledger *effective = stash ? stash : disk_sl;
    if (!err) {
        const struct rvn_endless_stash_char_seq *entry = stash_entry(effective, ch->char_id);
        if (stale_char(ch, effective, entry) ||
            (stash && (!entry || ch->last_stash_tx_seq != stash->seq)))
            err = E(STALE_STASH_SEQ);
    }
    free(disk_sl);
    return err;
}

static enum rvn_endless_err alloc_journal_object(struct journal_entry *entry)
{
    entry->obj = calloc(1, record_codecs[entry->kind].object_size);
    if (!entry->obj) return E(OOM);
    if (entry->kind == RECORD_STASH) {
        struct rvn_endless_stash *st = entry->obj;
        st->items = calloc(RVN_ENDLESS_STASH_CAP, sizeof *st->items);
        if (!st->items) return E(OOM);
    } else if (entry->kind == RECORD_FALLEN) {
        struct fallen_ledger *fallen = entry->obj;
        fallen->entries = calloc(RVN_ENDLESS_FALLEN_CAP, sizeof *fallen->entries);
        if (!fallen->entries) return E(OOM);
    }
    return RVN_ENDLESS_OK;
}

static void free_journal_object(struct journal_entry *entry)
{
    if (entry->kind == RECORD_STASH && entry->obj)
        free(((struct rvn_endless_stash *)entry->obj)->items);
    if (entry->kind == RECORD_FALLEN && entry->obj)
        free(((struct fallen_ledger *)entry->obj)->entries);
    free(entry->obj);
}

static enum rvn_endless_err decode_journal_entry(struct journal_entry *entry)
{
    enum rvn_endless_err err = alloc_journal_object(entry);
    if (err) return err;
    err = decode_checked_mem(
        entry->blob, entry->len, record_codecs[entry->kind].magic,
        record_codecs[entry->kind].fields, entry->obj);
    if (!err && record_identity(entry->kind, entry->obj) != entry->key)
        err = E(FORMAT);
    if (!err && entry->kind == RECORD_CHAR) err = validate_char(entry->obj);
    return err;
}

static uint64_t sidecar_seq(enum record_kind kind, const void *obj)
{
    switch (kind) {
    case RECORD_CHAR: return ((const struct rvn_endless_char *)obj)->char_claim_seq;
    case RECORD_STASH: return ((const struct rvn_endless_stash *)obj)->stash_tx_seq;
    case RECORD_SESSION: return ((const struct rvn_endless_session *)obj)->world_claim_seq;
    default: return 0;
    }
}

static enum rvn_endless_err check_journal_sidecar(const struct io_dirs *d,
                                                const struct journal_entry *entry)
{
    enum record_kind kind = entry->kind;
    if (kind != RECORD_CHAR && kind != RECORD_STASH && kind != RECORD_SESSION)
        return RVN_ENDLESS_OK;

    char name[48];
    int dir_fd;
    if (!record_location(d, kind, entry->key, &dir_fd, name)) return E(IO);
    struct journal_entry old = {.kind = kind};
    int missing;
    enum rvn_endless_err err = read_file_at(dir_fd, name, envelope_limit,
                                           &old.blob, &old.len, &missing);
    if (err) return missing ? RVN_ENDLESS_OK : err;

    err = alloc_journal_object(&old);
    if (!err)
        err = decode_checked_mem(old.blob, old.len, record_codecs[kind].magic,
                                 record_codecs[kind].fields, old.obj);
    if (!err) {
        uint64_t old_seq = sidecar_seq(kind, old.obj);
        uint64_t next_seq = sidecar_seq(kind, entry->obj);
        if (record_identity(kind, old.obj) != entry->key || old_seq > next_seq ||
            (old_seq == next_seq &&
             (old.len != entry->len || memcmp(old.blob, entry->blob, old.len) != 0)))
            err = kind == RECORD_STASH ? E(STALE_STASH_SEQ) : E(WORLD_ROLLBACK);
    }
    free_journal_object(&old);
    free(old.blob);
    return err;
}

static int journal_destination_ok(int dir_fd, const char *name)
{
    struct stat st;
    if (fstatat(dir_fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0)
        return S_ISREG(st.st_mode);
    return errno == ENOENT;
}

static enum rvn_endless_err process_journal_entries(const struct io_dirs *d,
    struct codec body, uint64_t count, int publish)
{
    if (!count || count > journal_max_entries ||
        count > body.left / (journal_entry_header + envelope_overhead))
        return E(FORMAT);
    struct journal_entry *entries = NULL;
    if (!publish) {
        entries = calloc((size_t)count, sizeof *entries);
        if (!entries) return E(OOM);
    }
    enum rvn_endless_err err = RVN_ENDLESS_OK;
    for (size_t i = 0; i < count && !err; ++i) {
        uint64_t kind = scalar(&body, 0, 4);
        uint64_t key = scalar(&body, 0, 8);
        uint64_t len = scalar(&body, 0, 4);
        char name[48];
        int dir_fd;
        if (body.err || kind > RECORD_FALLEN || len < envelope_overhead ||
            len > envelope_limit || len > body.left ||
            ((kind == RECORD_STASH || kind == RECORD_STASH_LEDGER) && key > 1) ||
            !record_location(d, (enum record_kind)kind, key, &dir_fd, name)) {
            err = E(FORMAT);
            break;
        }
        if (publish) {
            int renamed;
            err = write_atomic_at(dir_fd, name, body.data, (size_t)len, &renamed);
        } else {
            for (size_t j = 0; j < i; ++j)
                if (entries[j].kind == (enum record_kind)kind && entries[j].key == key)
                    err = E(FORMAT);
            if (err) break;
            /* The validation pass checks every destination before publishing starts. */
            if (dir_fd >= 0 && !journal_destination_ok(dir_fd, name)) {
                err = E(IO);
                break;
            }
            entries[i] = (struct journal_entry){
                .kind = (enum record_kind)kind, .key = key,
                .blob = body.data, .len = (size_t)len
            };
            err = decode_journal_entry(&entries[i]);
        }
        body.data += (size_t)len;
        body.left -= (size_t)len;
    }
    if (!err && body.left) err = E(FORMAT);
    if (entries) {
        struct stash_ledger *stash = NULL;
        const struct rvn_endless_char *transfer = NULL;
        if (!err && !valid_journal_shape(entries, (size_t)count, &stash, &transfer))
            err = E(FORMAT);
        for (size_t i = 0; i < count && !err; ++i) {
            if (entries[i].kind == RECORD_CHAR)
                err = check_journal_char_stash(d, entries[i].obj, stash);
            if (!err) err = check_journal_ledger(d, &entries[i], transfer);
            if (!err) err = check_journal_sidecar(d, &entries[i]);
        }
        for (size_t i = 0; i < count; ++i) free_journal_object(&entries[i]);
        free(entries);
    }
    return err;
}

/* The validation pass has already checked the journal layout and entry kinds. */
static enum rvn_endless_err preflight_journal_destinations(const struct io_dirs *d,
    struct codec body, uint64_t count)
{
    for (uint64_t i = 0; i < count; ++i) {
        uint64_t kind = scalar(&body, 0, 4);
        uint64_t key = scalar(&body, 0, 8);
        size_t len = (size_t)scalar(&body, 0, 4);
        char name[48];
        int dir_fd;
        if (!record_location(d, (enum record_kind)kind, key, &dir_fd, name) ||
            dir_fd < 0 || !journal_destination_ok(dir_fd, name))
            return E(IO);
        body.data += len;
        body.left -= len;
    }
    return RVN_ENDLESS_OK;
}

static enum rvn_endless_err recover_tx_journal(struct io_dirs *d)
{
    if (d->ledgers_fd < 0) return RVN_ENDLESS_OK;

    uint8_t *buf;
    size_t len;
    int missing;
    enum rvn_endless_err err = read_file_at(d->ledgers_fd, journal_name, journal_limit,
                                           &buf, &len, &missing);
    if (err) return missing ? RVN_ENDLESS_OK : err;

    size_t data_len = len - envelope_checksum;
    struct codec tail = {
        .data = buf + data_len, .left = envelope_checksum, .reading = 1
    };
    struct codec body = {.data = buf + 4, .left = data_len - 4, .reading = 1};
    uint64_t version = scalar(&body, 0, 4);
    uint64_t count = scalar(&body, 0, 4);
    if (scalar(&tail, 0, envelope_checksum) != hash_bytes(buf, data_len))
        err = E(CHECKSUM);
    else if (memcmp(buf, "ETX1", 4) != 0)
        err = E(FORMAT);
    else if (version != 1u)
        err = E(VERSION_MISMATCH);
    if (!err) err = process_journal_entries(d, body, count, 0);
    if (!err && !d->writable) err = E(IO);
    if (!err) err = open_record_dirs(d, 1);
    if (!err) err = preflight_journal_destinations(d, body, count);
    /* A prior journal rename may have succeeded before its directory sync failed. */
    if (!err && sync_dir_fd(d->ledgers_fd) < 0) err = E(IO);
    if (!err) err = process_journal_entries(d, body, count, 1);
    if (!err) err = remove_journal(d->ledgers_fd);
    free(buf);
    return err;
}

static void sweep_orphan_temps(int dir_fd)
{
    if (dir_fd < 0) return;
    int scan_fd = dup(dir_fd);
    if (scan_fd < 0) return;
    DIR *dir = fdopendir(scan_fd);
    if (!dir) {
        close(scan_fd);
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, ".tmp.", 5) != 0) continue;
        const char *pid = ent->d_name + 5;
        size_t digits = strspn(pid, "0123456789");
        if (!digits || pid[digits] != '.') continue;
        const char *seq = pid + digits + 1;
        if (strlen(seq) != 16 || strspn(seq, "0123456789abcdefABCDEF") != 16)
            continue;
        struct stat st;
        if (fstatat(dir_fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISREG(st.st_mode))
            unlinkat(dir_fd, ent->d_name, 0);
    }
    closedir(dir);
}

static enum rvn_endless_err acquire_io_dirs(const char *save_root, int create_dirs,
                                           struct io_dirs *d)
{
    *d = (struct io_dirs){
        .root_fd = -1, .endless_fd = -1, .chr_fd = -1, .session_fd = -1,
        .ledgers_fd = -1, .lock_fd = -1
    };
    if (pthread_mutex_lock(&endless_io_lock) != 0) return E(IO);
    d->mutex_held = 1;

    enum rvn_endless_err err = E(IO);
    if (!*save_root) {
        err = E(ARG);
        goto fail;
    }
    /* Strip trailing slashes so O_NOFOLLOW applies to the save root itself. */
    char *root = strdup(save_root);
    if (!root) {
        err = E(OOM);
        goto fail;
    }
    size_t len = strlen(root);
    while (len > 1 && root[len - 1] == '/') root[--len] = 0;
    if (strcmp(root, "/") == 0) {
        free(root);
        goto fail;
    }
    char *slash = strrchr(root, '/');
    const char *leaf = slash ? slash + 1 : root;
    if (!*leaf || strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
        free(root);
        goto fail;
    }
    const int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int parent_fd = open(root[0] == '/' ? "/" : ".", flags);
    if (slash && parent_fd >= 0) {
        *slash = '\0';
        char *cursor = NULL;
        for (char *part = strtok_r(root, "/", &cursor); part;
             part = strtok_r(NULL, "/", &cursor)) {
            int fd = strcmp(part, "..") == 0 ? -1 : openat(parent_fd, part, flags);
            close(parent_fd);
            parent_fd = fd;
            if (fd < 0) break;
        }
    }
    if (parent_fd >= 0) {
        if (!create_dirs ||
            ((mkdirat(parent_fd, leaf, 0700) == 0 || errno == EEXIST) &&
             sync_dir_fd(parent_fd) == 0))
            d->root_fd = openat(parent_fd, leaf, flags);
        close(parent_fd);
    }
    free(root);
    if (d->root_fd < 0) goto fail;
    struct stat st, root_st;
    if (stat("/", &root_st) != 0 || fstat(d->root_fd, &st) != 0 ||
        (st.st_dev == root_st.st_dev && st.st_ino == root_st.st_ino))
        goto fail;

    err = open_dir_nofollow(d->root_fd, "endless", create_dirs, 0, &d->endless_fd);
    if (err) goto fail;

    err = E(IO);
    d->writable = 1;
    d->lock_fd = openat(d->endless_fd, ".lock",
                        O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
    if (d->lock_fd < 0 && !create_dirs && (errno == EROFS || errno == EACCES)) {
        d->writable = 0;
        d->lock_fd = openat(d->endless_fd, ".lock",
                            O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    }
    if (d->lock_fd < 0 || fstat(d->lock_fd, &st) < 0 || !S_ISREG(st.st_mode))
        goto fail;

    struct flock fl = {.l_type = d->writable ? F_WRLCK : F_RDLCK, .l_whence = SEEK_SET};
    int locked;
    do {
        locked = fcntl(d->lock_fd, F_SETLKW, &fl);
    } while (locked < 0 && errno == EINTR);
    if (locked < 0) goto fail;

    err = open_record_dirs(d, 0);
    if (!err) err = recover_tx_journal(d);
    if (!err && create_dirs) err = open_record_dirs(d, 1);
    if (!err && d->writable) {
        sweep_orphan_temps(d->endless_fd);
        sweep_orphan_temps(d->chr_fd);
        sweep_orphan_temps(d->session_fd);
        sweep_orphan_temps(d->ledgers_fd);
    }
    if (!err) return RVN_ENDLESS_OK;

fail:
    release_io_dirs(d);
    return err;
}

static enum rvn_endless_err encode_record(const struct io_dirs *d, struct record_write *record)
{
    char name[48];
    int dir_fd;
    if (!record_location(d, record->kind, record->key, &dir_fd, name) || dir_fd < 0)
        return E(IO);
    struct stat target;
    if (fstatat(dir_fd, name, &target, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(target.st_mode)) return E(IO);
    } else if (errno != ENOENT) {
        return E(IO);
    }
    return encode_checked(record_codecs[record->kind].magic,
        record_codecs[record->kind].fields, record->obj, &record->blob, &record->len);
}

static enum rvn_endless_err write_records(const struct io_dirs *d,
    struct record_write *records, size_t count, int *out_committed)
{
    *out_committed = 0;
    if (!d->writable || d->ledgers_fd < 0) return E(IO);
    if (!count || count > journal_max_entries) return E(LIMIT);
    size_t len = envelope_overhead;
    enum rvn_endless_err err = RVN_ENDLESS_OK;
    for (size_t i = 0; i < count && !err; ++i) {
        err = encode_record(d, &records[i]);
        size_t entry_len = journal_entry_header + records[i].len;
        if (!err && entry_len > journal_limit - len) err = E(LIMIT);
        if (!err) len += entry_len;
    }

    uint8_t *buf = NULL;
    if (!err) {
        buf = malloc(len);
        if (!buf) err = E(OOM);
    }
    if (!err) {
        memcpy(buf, "ETX1", 4);
        struct codec header = {.data = buf + 4, .left = envelope_header - 4};
        scalar(&header, 1u, 4);
        scalar(&header, count, 4);
        struct codec body = {.data = header.data, .left = len - envelope_overhead};
        struct codec cursor = body;
        for (size_t i = 0; i < count; ++i) {
            scalar(&cursor, records[i].kind, 4);
            scalar(&cursor, records[i].key, 8);
            scalar(&cursor, records[i].len, 4);
            memcpy(cursor.data, records[i].blob, records[i].len);
            cursor.data += records[i].len;
            cursor.left -= records[i].len;
        }
        struct codec tail = {.data = cursor.data, .left = envelope_checksum};
        scalar(&tail, hash_bytes(buf, len - envelope_checksum), envelope_checksum);

        body.reading = 1;
        err = process_journal_entries(d, body, count, 0);
        if (!err) {
            int renamed = 0;
            err = write_atomic_at(d->ledgers_fd, journal_name, buf, len, &renamed);
            if (renamed) *out_committed = 1;
        }
        if (err == RVN_ENDLESS_OK) err = process_journal_entries(d, body, count, 1);
        if (err == RVN_ENDLESS_OK) err = remove_journal(d->ledgers_fd);
    }
    free(buf);
    for (size_t i = 0; i < count; ++i) free(records[i].blob);
    return err && *out_committed ? E(COMMITTED_RECOVERY) : err;
}

static enum rvn_endless_err check_char_ledger(const struct io_dirs *d,
    const struct rvn_endless_char *ch, int is_load)
{
    struct char_ledger ledger = {0};
    int missing;
    enum rvn_endless_err err = read_record(d, RECORD_CHAR_LEDGER,
                                           ch->char_id, &ledger, &missing);
    if (missing) {
        if (is_load) return E(WORLD_ROLLBACK);
        err = require_record_absent(d, RECORD_CHAR, ch->char_id,
                                    E(WORLD_ROLLBACK));
        if (err) return err;
    } else {
        if (err) return err;
        if (ledger.char_id != ch->char_id) return E(FORMAT);
        if (ledger.is_hardcore != ch->is_hardcore) return E(MODE_MISMATCH);
        if (ledger.hc_dead && (!is_load || !ch->hc_dead)) return E(HC_DEAD);
        if (is_load && ledger.hc_dead != ch->hc_dead) return E(WORLD_ROLLBACK);
    }
    if (!is_load && ch->hc_dead && !ch->is_hardcore) return E(FORMAT);
    if (ch->char_claim_seq != ledger.last_claim_seq) return E(WORLD_ROLLBACK);
    return RVN_ENDLESS_OK;
}

static int stale_char(const struct rvn_endless_char *ch,
                      const struct stash_ledger *ledger,
                      const struct rvn_endless_stash_char_seq *entry)
{
    uint64_t expected_seq = entry ? entry->last_stash_tx_seq : 0;
    return ch->last_stash_tx_seq != expected_seq || expected_seq > ledger->seq;
}

static enum rvn_endless_err read_stash_ledger(const struct io_dirs *d, uint8_t mode,
                                             struct stash_ledger *ledger,
                                             int require_ledger)
{
    int missing;
    enum rvn_endless_err err = read_record(d, RECORD_STASH_LEDGER,
                                           mode, ledger, &missing);
    if (!missing) {
        if (!err && ledger->is_hardcore != mode) return E(MODE_MISMATCH);
        return err;
    }
    if (require_ledger) return E(STALE_STASH_SEQ);
    return require_record_absent(d, RECORD_STASH, mode, E(STALE_STASH_SEQ));
}

static enum rvn_endless_err validate_char(const struct rvn_endless_char *ch)
{
    if (ch->bag_count > RVN_ENDLESS_CHAR_BAG_CAP) return E(ARG);
    if (ch->version != RVN_ENDLESS_SIM_COMPAT_VERSION) return E(VERSION_MISMATCH);
    return RVN_ENDLESS_OK;
}

enum rvn_endless_err rvn_endless_char_save(const char *save_root,
                                          struct rvn_endless_char *ch)
{
    if (!save_root || !ch) return E(ARG);

    struct io_dirs dirs;
    enum rvn_endless_err err = acquire_io_dirs(save_root, 1, &dirs);
    struct rvn_endless_char *ch_next = NULL;
    struct stash_ledger *ledger = NULL;
    if (!err) {
        ch_next = malloc(sizeof *ch_next);
        ledger = calloc(1, sizeof *ledger);
        if (!ch_next || !ledger) err = E(OOM);
    }
    if (!err) {
        *ch_next = *ch;
        err = validate_char(ch_next);
        if (!err) {
            struct codec check = {.left = envelope_limit - envelope_overhead};
            char_fields(&check, ch_next);
            err = check.err;
        }
    }
    if (!err) err = check_char_ledger(&dirs, ch_next, 0);
    if (!err) err = read_stash_ledger(&dirs, ch_next->is_hardcore, ledger,
                                      ch_next->last_stash_tx_seq > 0);
    if (!err && stale_char(ch_next, ledger, stash_entry(ledger, ch_next->char_id)))
        err = E(STALE_STASH_SEQ);
    if (!err && ch_next->char_claim_seq == UINT64_MAX) err = E(LIMIT);
    if (!err) {
        ++ch_next->char_claim_seq;
        struct char_ledger cl = {
            .char_id = ch_next->char_id, .last_claim_seq = ch_next->char_claim_seq,
            .hc_dead = ch_next->hc_dead, .is_hardcore = ch_next->is_hardcore
        };
        struct record_write records[] = {
            {.kind = RECORD_CHAR_LEDGER, .key = ch_next->char_id, .obj = &cl},
            {.kind = RECORD_CHAR, .key = ch_next->char_id, .obj = ch_next}
        };
        int committed;
        err = write_records(&dirs, records, 2, &committed);
        if (!err || committed) ch->char_claim_seq = ch_next->char_claim_seq;
    }
    release_io_dirs(&dirs);
    free(ch_next);
    free(ledger);
    return err;
}

enum rvn_endless_err rvn_endless_char_load(const char *save_root, uint64_t char_id,
                                          struct rvn_endless_char *out)
{
    if (!save_root || !*save_root || !out) return E(ARG);
    struct rvn_endless_char *tmp = calloc(1, sizeof *tmp);
    struct stash_ledger *ledger = calloc(1, sizeof *ledger);
    enum rvn_endless_err err = E(OOM);
    if (tmp && ledger) {
        struct io_dirs dirs;
        err = acquire_io_dirs(save_root, 0, &dirs);
        if (!err) err = read_record(&dirs, RECORD_CHAR, char_id, tmp, NULL);
        if (!err && tmp->char_id != char_id) err = E(FORMAT);
        if (!err) err = check_char_ledger(&dirs, tmp, 1);
        if (!err) {
            err = read_stash_ledger(&dirs, tmp->is_hardcore, ledger,
                                    tmp->last_stash_tx_seq > 0);
            if (!err && stale_char(tmp, ledger, stash_entry(ledger, char_id)))
                err = E(STALE_STASH_SEQ);
        }
        if (!err) *out = *tmp;
        release_io_dirs(&dirs);
    }
    free(ledger);
    free(tmp);
    return err;
}

enum rvn_endless_err rvn_endless_stash_save(const char *save_root,
                                           struct rvn_endless_stash *st)
{
    if (!save_root || !st) return E(ARG);

    struct io_dirs dirs;
    enum rvn_endless_err err = acquire_io_dirs(save_root, 1, &dirs);
    struct rvn_endless_stash st_next = {0};
    struct rvn_endless_item *items = NULL;
    struct stash_ledger *ledger = NULL;
    if (!err) {
        st_next = *st;
        if (!st_next.items || st_next.is_hardcore > 1 ||
            st_next.item_count > RVN_ENDLESS_STASH_CAP) err = E(ARG);
        else if (st_next.version != RVN_ENDLESS_SIM_COMPAT_VERSION)
            err = E(VERSION_MISMATCH);
    }
    if (!err) {
        items = malloc(RVN_ENDLESS_STASH_CAP * sizeof *items);
        ledger = calloc(1, sizeof *ledger);
        if (!items || !ledger) err = E(OOM);
    }
    if (!err) {
        memcpy(items, st_next.items, st_next.item_count * sizeof *items);
        st_next.items = items;
        struct codec check = {.left = envelope_limit - envelope_overhead};
        stash_fields(&check, &st_next);
        err = check.err;
    }
    if (!err) err = read_stash_ledger(&dirs, st_next.is_hardcore, ledger, 0);
    if (!err && st_next.stash_tx_seq != ledger->seq) err = E(STALE_STASH_SEQ);
    if (!err && ledger->seq == UINT64_MAX) err = E(LIMIT);
    if (!err) {
        ledger->is_hardcore = st_next.is_hardcore;
        st_next.stash_tx_seq = ++ledger->seq;
        struct record_write records[] = {
            {.kind = RECORD_STASH_LEDGER, .key = st_next.is_hardcore, .obj = ledger},
            {.kind = RECORD_STASH, .key = st_next.is_hardcore, .obj = &st_next}
        };
        int committed;
        err = write_records(&dirs, records, 2, &committed);
        if (!err || committed) st->stash_tx_seq = st_next.stash_tx_seq;
    }
    release_io_dirs(&dirs);
    free(items);
    free(ledger);
    return err;
}

enum rvn_endless_err rvn_endless_stash_load(const char *save_root, int is_hardcore,
                                           struct rvn_endless_stash *out)
{
    if (!save_root || !*save_root || !out) return E(ARG);
    uint8_t mode = is_hardcore != 0;
    struct rvn_endless_stash tmp = {
        .items = calloc(RVN_ENDLESS_STASH_CAP, sizeof *tmp.items)
    };
    struct stash_ledger *ledger = calloc(1, sizeof *ledger);
    enum rvn_endless_err err = E(OOM);
    if (tmp.items && ledger) {
        struct io_dirs dirs;
        err = acquire_io_dirs(save_root, 0, &dirs);
        if (!err) err = read_record(&dirs, RECORD_STASH, mode, &tmp, NULL);
        if (!err && tmp.is_hardcore != mode) err = E(MODE_MISMATCH);
        if (!err) {
            err = read_stash_ledger(&dirs, mode, ledger, 1);
            if (!err && tmp.stash_tx_seq != ledger->seq)
                err = E(STALE_STASH_SEQ);
        }
        if (!err) {
            if (out->items) {
                memcpy(out->items, tmp.items, RVN_ENDLESS_STASH_CAP * sizeof *tmp.items);
                free(tmp.items);
                tmp.items = out->items;
            }
            *out = tmp;
            tmp.items = NULL;
        }
        release_io_dirs(&dirs);
    }
    free(ledger);
    free(tmp.items);
    return err;
}

static enum rvn_endless_err stash_transfer(const char *root,
    struct rvn_endless_char *ch, struct rvn_endless_stash *st,
    uint32_t idx, int is_ranked, int deposit)
{
    if (!root || !*root || !ch || !st) return E(ARG);

    struct rvn_endless_char *ch_next = malloc(sizeof *ch_next);
    struct stash_ledger *ledger = calloc(1, sizeof *ledger);
    struct rvn_endless_stash st_next = {0};
    struct rvn_endless_item *items = NULL;
    struct io_dirs dirs;
    enum rvn_endless_err err = acquire_io_dirs(root, 1, &dirs);
    if (!err && (!ch_next || !ledger)) err = E(OOM);
    if (!err) {
        *ch_next = *ch;
        st_next = *st;
        items = st_next.items;
        st_next.items = NULL;
        if (!items) err = E(ARG);
        else if (is_ranked) err = E(RANKED_FORBIDDEN);
        else if (ch_next->is_hardcore != st_next.is_hardcore) err = E(MODE_MISMATCH);
        else if (ch_next->hc_dead) err = E(HC_DEAD);
        else if (ch_next->bag_count > RVN_ENDLESS_CHAR_BAG_CAP ||
                 st_next.item_count > RVN_ENDLESS_STASH_CAP ||
                 idx >= (deposit ? ch_next->bag_count : st_next.item_count)) err = E(ARG);
        else if (deposit ? st_next.item_count == RVN_ENDLESS_STASH_CAP
                         : ch_next->bag_count == RVN_ENDLESS_CHAR_BAG_CAP) err = E(NO_SPACE);
        else if (ch_next->version != RVN_ENDLESS_SIM_COMPAT_VERSION ||
                 st_next.version != RVN_ENDLESS_SIM_COMPAT_VERSION) err = E(VERSION_MISMATCH);
    }
    if (!err) {
        st_next.items = calloc(RVN_ENDLESS_STASH_CAP, sizeof *st_next.items);
        if (!st_next.items) err = E(OOM);
    }
    if (!err) err = check_char_ledger(&dirs, ch_next, 0);
    if (!err && ch_next->char_claim_seq == UINT64_MAX) err = E(LIMIT);
    if (!err) err = read_stash_ledger(&dirs, st_next.is_hardcore, ledger, 0);
    struct rvn_endless_stash_char_seq *entry = NULL;
    if (!err) {
        entry = stash_entry(ledger, ch_next->char_id);
        if (st_next.stash_tx_seq != ledger->seq || stale_char(ch_next, ledger, entry))
            err = E(STALE_STASH_SEQ);
        else if (ledger->seq == UINT64_MAX ||
                 (!entry && ledger->count == RVN_ENDLESS_STASH_LEDGER_MAX_CHARS))
            err = E(LIMIT);
    }
    if (!err) {
        memcpy(st_next.items, items, st_next.item_count * sizeof *items);

        struct rvn_endless_item *src = deposit ? ch_next->bag : st_next.items;
        struct rvn_endless_item *dst = deposit ? st_next.items : ch_next->bag;
        uint32_t *src_count = deposit ? &ch_next->bag_count : &st_next.item_count;
        uint32_t *dst_count = deposit ? &st_next.item_count : &ch_next->bag_count;
        dst[(*dst_count)++] = src[idx];
        --*src_count;
        memmove(&src[idx], &src[idx + 1], (*src_count - idx) * sizeof *src);
        memset(&src[*src_count], 0, sizeof *src);

        ledger->is_hardcore = st_next.is_hardcore;
        st_next.stash_tx_seq = ++ledger->seq;
        ch_next->last_stash_tx_seq = ledger->seq;
        ++ch_next->char_claim_seq;
        if (!entry) entry = &ledger->entries[ledger->count++];
        *entry = (struct rvn_endless_stash_char_seq){
            .char_id = ch_next->char_id, .last_stash_tx_seq = ledger->seq
        };

        struct char_ledger cl = {
            .char_id = ch_next->char_id, .last_claim_seq = ch_next->char_claim_seq,
            .hc_dead = ch_next->hc_dead, .is_hardcore = ch_next->is_hardcore
        };
        struct record_write records[] = {
            {.kind = RECORD_STASH_LEDGER, .key = st_next.is_hardcore, .obj = ledger},
            {.kind = RECORD_CHAR_LEDGER, .key = ch_next->char_id, .obj = &cl},
            {.kind = RECORD_CHAR, .key = ch_next->char_id, .obj = ch_next},
            {.kind = RECORD_STASH, .key = st_next.is_hardcore, .obj = &st_next}
        };
        int committed;
        err = write_records(&dirs, records, sizeof records / sizeof records[0],
                            &committed);
        if (!err || committed) {
            memcpy(items, st_next.items, RVN_ENDLESS_STASH_CAP * sizeof *items);
            st->item_count = st_next.item_count;
            st->stash_tx_seq = st_next.stash_tx_seq;
            *ch = *ch_next;
        }
    }
    release_io_dirs(&dirs);
    free(st_next.items);
    free(ledger);
    free(ch_next);
    return err;
}

enum rvn_endless_err rvn_endless_stash_deposit(const char *save_root,
    struct rvn_endless_char *ch, struct rvn_endless_stash *st,
    uint32_t bag_idx, int is_ranked)
{
    return stash_transfer(save_root, ch, st, bag_idx, is_ranked, 1);
}

enum rvn_endless_err rvn_endless_stash_withdraw(const char *save_root,
    struct rvn_endless_char *ch, struct rvn_endless_stash *st,
    uint32_t stash_idx, int is_ranked)
{
    return stash_transfer(save_root, ch, st, stash_idx, is_ranked, 0);
}

static enum rvn_endless_err validate_session_roster(const struct io_dirs *d,
    struct rvn_endless_session *s, int is_load)
{
    struct rvn_endless_char *tmp = calloc(1, sizeof *tmp);
    struct stash_ledger *ledger = is_load ? calloc(1, sizeof *ledger) : NULL;
    enum rvn_endless_err err = RVN_ENDLESS_OK;
    if (!tmp || (is_load && !ledger)) err = E(OOM);

    uint8_t mask = s->active_seat_mask;
    for (size_t k = 0; k < RVN_ENDLESS_MAX_SEATS && !err; ++k) {
        unsigned bit = 1u << k;
        if (!(mask & bit)) continue;
        uint64_t char_id = s->seat_char_ids[k];
        memset(tmp, 0, sizeof *tmp);
        err = read_record(d, RECORD_CHAR, char_id, tmp, NULL);
        if (!err && tmp->char_id != char_id) err = E(FORMAT);
        if (!err && tmp->is_hardcore != s->is_hardcore) err = E(MODE_MISMATCH);
        if (!err) err = check_char_ledger(d, tmp, 1);
        if (!err && tmp->hc_dead) err = E(HC_DEAD);
        if (err == E(HC_DEAD) && is_load) {
            mask &= (uint8_t)~bit;
            err = mask ? RVN_ENDLESS_OK : E(HC_DEAD);
            continue;
        }
        if (!err && tmp->unlocked_tier < s->ascension_tier) err = E(TIER_LOCKED);
        if (!err && is_load) {
            memset(ledger, 0, sizeof *ledger);
            err = read_stash_ledger(d, tmp->is_hardcore, ledger,
                                    tmp->last_stash_tx_seq > 0);
            if (!err && stale_char(tmp, ledger, stash_entry(ledger, char_id)))
                err = E(STALE_STASH_SEQ);
        }
    }
    if (!err && mask != s->active_seat_mask) {
        s->active_seat_mask = mask;
        s->players_n = active_seat_count(mask);
    }
    free(ledger);
    free(tmp);
    return err;
}

static enum rvn_endless_err read_fallen_ledger(const struct io_dirs *dirs,
                                              struct journal_entry *record)
{
    enum rvn_endless_err err = alloc_journal_object(record);
    if (err) return err;
    int missing;
    err = read_record(dirs, RECORD_FALLEN, 0, record->obj, &missing);
    return missing ? RVN_ENDLESS_OK : err;
}

enum rvn_endless_err rvn_endless_fallen_read_all(const char *save_root,
    struct rvn_endless_fallen_entry **out_entries, size_t *out_count)
{
    if (!save_root || !out_entries || !out_count) return E(ARG);
    *out_entries = NULL;
    *out_count = 0;
    struct io_dirs dirs;
    struct journal_entry record = {.kind = RECORD_FALLEN};
    enum rvn_endless_err err = acquire_io_dirs(save_root, 0, &dirs);
    if (!err) err = read_fallen_ledger(&dirs, &record);
    if (!err) {
        struct fallen_ledger *fallen = record.obj;
        if (fallen->count) {
            *out_entries = fallen->entries;
            *out_count = fallen->count;
            fallen->entries = NULL;
        }
    }
    free_journal_object(&record);
    release_io_dirs(&dirs);
    return err;
}

static enum rvn_endless_err prepare_hc_session(const struct io_dirs *dirs,
    const struct rvn_endless_session *s, uint64_t victim_id,
    struct rvn_endless_session *next, struct world_ledger *ledger)
{
    if (s->is_ranked) return E(RANKED_FORBIDDEN);
    if (s->is_hardcore != 1) return E(MODE_MISMATCH);
    if (s->version != RVN_ENDLESS_SIM_COMPAT_VERSION) return E(VERSION_MISMATCH);
    if (!valid_session_players(s->active_seat_mask, s->players_n) ||
        !session_has_char(s, victim_id))
        return E(ARG);

    int missing;
    enum rvn_endless_err err = read_record(dirs, RECORD_WORLD_LEDGER,
                                           s->session_id, ledger, &missing);
    if (missing) return E(WORLD_ROLLBACK);
    if (err) return err;
    if (!world_ledger_identity_matches(ledger, s) ||
        !valid_uber_advance(ledger, s->uber_portal_open, s->uber_bosses_cleared))
        return E(WORLD_ROLLBACK);

    err = read_record(dirs, RECORD_SESSION, s->session_id, next, &missing);
    if (missing) return E(WORLD_ROLLBACK);
    if (err) return err;
    if (!world_ledger_matches(ledger, next)) return E(WORLD_ROLLBACK);
    err = validate_session_roster(dirs, next, 1);
    if (err) return err;
    if (next->active_seat_mask != s->active_seat_mask ||
        memcmp(next->seat_char_ids, s->seat_char_ids, sizeof s->seat_char_ids) != 0)
        return E(WORLD_ROLLBACK);

    *next = *s;
    for (size_t i = 0; i < RVN_ENDLESS_MAX_SEATS; ++i)
        if (next->seat_char_ids[i] == victim_id)
            next->active_seat_mask &= (uint8_t)~(1u << i);

    /* Leave the last seat in the saved roster so loading reports HC_DEAD. */
    if (next->active_seat_mask) {
        if (ledger->seq == UINT64_MAX) return E(LIMIT);
        next->players_n = active_seat_count(next->active_seat_mask);
        next->world_claim_seq = ++ledger->seq;
        ledger->uber_portal_open = next->uber_portal_open;
        ledger->uber_bosses_cleared = next->uber_bosses_cleared;
    }
    return RVN_ENDLESS_OK;
}

enum rvn_endless_err rvn_endless_hc_commit_tx(const char *save_root,
    struct rvn_endless_session *s_opt, struct rvn_endless_char *victim,
    struct rvn_endless_char *recipients, size_t recipient_count,
    const struct rvn_endless_fallen_entry *entry)
{
    if (!save_root || !*save_root || !victim || !entry ||
        (recipient_count && !recipients))
        return E(ARG);
    if (recipient_count >= RVN_ENDLESS_MAX_SEATS) return E(LIMIT);

    struct io_dirs dirs;
    enum rvn_endless_err err = acquire_io_dirs(save_root, 1, &dirs);
    struct journal_entry hall = {.kind = RECORD_FALLEN};
    struct world_ledger world = {0};
    size_t char_count = recipient_count + 1u;
    struct rvn_endless_char *chars = NULL;
    struct rvn_endless_session *next = NULL;
    if (!err) {
        chars = calloc(char_count, sizeof *chars);
        if (s_opt) next = calloc(1, sizeof *next);
        if (!chars || (s_opt && !next)) err = E(OOM);
    }
    if (!err) {
        chars[0] = *victim;
        if (recipient_count)
            memcpy(chars + 1, recipients, recipient_count * sizeof *chars);
    }
    for (size_t i = 0; i < char_count && !err; ++i) {
        const struct rvn_endless_char *ch = &chars[i];
        err = validate_char(ch);
        if (!err && ch->is_hardcore != 1) err = E(MODE_MISMATCH);
        if (!err && ch->hc_dead) err = E(HC_DEAD);
        for (size_t j = 0; j < i && !err; ++j)
            if (ch->char_id == chars[j].char_id) err = E(ARG);
        if (!err) err = check_char_ledger(&dirs, ch, 0);
        if (!err) err = check_journal_char_stash(&dirs, ch, NULL);
        if (!err && ch->char_claim_seq == UINT64_MAX) err = E(LIMIT);
    }
    if (!err && s_opt) {
        if (entry->ascension_tier != s_opt->ascension_tier) err = E(ARG);
        if (!err) err = prepare_hc_session(&dirs, s_opt, victim->char_id, next, &world);
        for (size_t i = 1; i < char_count && !err; ++i)
            if (!session_has_char(next, chars[i].char_id)) err = E(ARG);
    }
    if (!err) err = read_fallen_ledger(&dirs, &hall);
    struct fallen_ledger *fallen = hall.obj;
    if (!err && fallen->seq == UINT64_MAX) err = E(LIMIT);
    if (!err) {
        /* Permanent death must still commit after the Hall reaches capacity. */
        if (fallen->count == RVN_ENDLESS_FALLEN_CAP) {
            --fallen->count;
            memmove(fallen->entries, fallen->entries + 1,
                    fallen->count * sizeof *fallen->entries);
        }
        fallen->entries[fallen->count++] = *entry;
        ++fallen->seq;
        chars[0].hc_dead = 1;

        struct record_write records[journal_max_entries] = {
            {.kind = RECORD_FALLEN, .obj = fallen}
        };
        struct char_ledger ledgers[RVN_ENDLESS_MAX_SEATS];
        size_t count = 1;
        for (size_t i = 0; i < char_count; ++i) {
            struct rvn_endless_char *ch = &chars[i];
            ledgers[i] = (struct char_ledger){
                .char_id = ch->char_id, .last_claim_seq = ++ch->char_claim_seq,
                .hc_dead = ch->hc_dead, .is_hardcore = ch->is_hardcore
            };
            records[count++] = (struct record_write){
                .kind = RECORD_CHAR_LEDGER, .key = ch->char_id, .obj = &ledgers[i]
            };
            records[count++] = (struct record_write){
                .kind = RECORD_CHAR, .key = ch->char_id, .obj = ch
            };
        }
        int save_session = next && next->active_seat_mask;
        if (save_session) {
            records[count++] = (struct record_write){
                .kind = RECORD_WORLD_LEDGER, .key = next->session_id, .obj = &world
            };
            records[count++] = (struct record_write){
                .kind = RECORD_SESSION, .key = next->session_id, .obj = next
            };
        }
        int committed;
        err = write_records(&dirs, records, count, &committed);
        if (committed) {
            *victim = chars[0];
            if (recipient_count)
                memcpy(recipients, chars + 1, recipient_count * sizeof *chars);
            if (save_session) *s_opt = *next;
        }
    }
    free_journal_object(&hall);
    release_io_dirs(&dirs);
    free(next);
    free(chars);
    return err;
}

enum rvn_endless_err rvn_endless_session_create(const char *save_root,
                                               struct rvn_endless_session *s)
{
    if (!save_root || !*save_root || !s) return E(ARG);
    struct rvn_endless_session *next = malloc(sizeof *next);
    if (!next) return E(OOM);
    struct io_dirs dirs;
    struct world_ledger existing = {0};
    int missing = 0;
    enum rvn_endless_err err = acquire_io_dirs(save_root, 1, &dirs);
    if (!err) {
        *next = *s;
        if (next->is_ranked > 1) err = E(ARG);
        else if (next->is_ranked) err = E(RANKED_FORBIDDEN);
        else if (next->version != RVN_ENDLESS_SIM_COMPAT_VERSION)
            err = E(VERSION_MISMATCH);
        else if (next->ascension_tier > RVN_ENDLESS_TIER_HELL ||
                 next->is_hardcore > 1 ||
                 !valid_session_players(next->active_seat_mask, next->players_n))
            err = E(ARG);
        if (!err) {
            struct codec check = {.left = envelope_limit - envelope_overhead};
            session_fields(&check, next);
            err = check.err;
        }
    }
    if (!err) err = require_record_absent(&dirs, RECORD_SESSION,
                                          next->session_id, E(WORLD_ROLLBACK));
    if (!err) err = read_record(&dirs, RECORD_WORLD_LEDGER,
                                 next->session_id, &existing, &missing);
    if (missing) err = RVN_ENDLESS_OK;
    else if (!err) err = E(WORLD_ROLLBACK);
    if (!err) err = validate_session_roster(&dirs, next, 0);
    if (!err) {
        next->world_claim_seq = 0;
        struct world_ledger ledger = {
            .id = next->session_id, .seq = 0, .world_seed = next->world_seed,
            .manifest_digest = rvn_endless_manifest_digest(&next->manifest),
            .is_hardcore = next->is_hardcore, .is_ranked = next->is_ranked,
            .ascension_tier = next->ascension_tier, .seed_rerolls = next->seed_rerolls,
            .uber_portal_open = next->uber_portal_open,
            .uber_bosses_cleared = next->uber_bosses_cleared
        };
        struct record_write records[] = {
            {.kind = RECORD_WORLD_LEDGER, .key = next->session_id, .obj = &ledger},
            {.kind = RECORD_SESSION, .key = next->session_id, .obj = next}
        };
        int committed;
        err = write_records(&dirs, records, sizeof records / sizeof records[0],
                            &committed);
        if (!err || committed) *s = *next;
    }
    release_io_dirs(&dirs);
    free(next);
    return err;
}

enum rvn_endless_err rvn_endless_session_commit_claim(const char *save_root,
    struct rvn_endless_session *s, struct rvn_endless_char *touched_chars,
    size_t touched_count)
{
    if (!save_root || !*save_root || !s || (touched_count && !touched_chars))
        return E(ARG);
    if (touched_count > RVN_ENDLESS_MAX_SEATS) return E(LIMIT);
    size_t count = 2u + touched_count * 2u;

    struct io_dirs dirs;
    struct world_ledger ledger = {0};
    int missing = 0;
    enum rvn_endless_err err = acquire_io_dirs(save_root, 1, &dirs);
    struct rvn_endless_session *next = NULL;
    struct rvn_endless_session *ses_disk = NULL;
    struct rvn_endless_char *next_chars = NULL;
    if (!err) {
        next = malloc(sizeof *next);
        ses_disk = calloc(1, sizeof *ses_disk);
        if (touched_count) next_chars = malloc(touched_count * sizeof *next_chars);
        if (!next || !ses_disk || (touched_count && !next_chars)) err = E(OOM);
    }
    if (!err) {
        *next = *s;
        if (touched_count)
            memcpy(next_chars, touched_chars, touched_count * sizeof *next_chars);
        if (next->is_ranked > 1) err = E(ARG);
        else if (next->is_ranked) err = E(RANKED_FORBIDDEN);
        else if (next->version != RVN_ENDLESS_SIM_COMPAT_VERSION)
            err = E(VERSION_MISMATCH);
        else if (next->ascension_tier > RVN_ENDLESS_TIER_HELL ||
                 next->is_hardcore > 1 ||
                 !valid_session_players(next->active_seat_mask, next->players_n))
            err = E(ARG);
    }
    if (!err) err = read_record(&dirs, RECORD_WORLD_LEDGER,
                                 next->session_id, &ledger, &missing);
    if (missing || (!err && (!world_ledger_identity_matches(&ledger, next) ||
                             !valid_uber_advance(&ledger, next->uber_portal_open,
                                                 next->uber_bosses_cleared))))
        err = E(WORLD_ROLLBACK);
    if (!err) {
        int ses_missing;
        err = read_record(&dirs, RECORD_SESSION, next->session_id, ses_disk, &ses_missing);
        if (!err && ses_disk->is_ranked) err = E(RANKED_FORBIDDEN);
        if (ses_missing || (!err && (ses_disk->session_id != next->session_id ||
                                     !world_ledger_matches(&ledger, ses_disk))))
            err = E(WORLD_ROLLBACK);
    }
    if (!err) err = validate_session_roster(&dirs, ses_disk, 1);
    if (!err) err = validate_session_roster(&dirs, next, 0);
    for (size_t i = 0; i < touched_count && !err; ++i) {
        uint64_t char_id = next_chars[i].char_id;
        if (!session_has_char(ses_disk, char_id) || !session_has_char(next, char_id)) {
            err = E(ARG);
            break;
        }
        for (size_t j = 0; j < i; ++j) {
            if (char_id == next_chars[j].char_id) {
                err = E(ARG);
                break;
            }
        }
    }
    if (!err && ledger.seq == UINT64_MAX) err = E(LIMIT);
    struct stash_ledger *stash_ledger = NULL;
    if (!err && touched_count != 0) {
        stash_ledger = calloc(1, sizeof *stash_ledger);
        if (!stash_ledger) err = E(OOM);
        else err = read_stash_ledger(&dirs, next->is_hardcore, stash_ledger,
                                     0);
    }
    for (size_t i = 0; i < touched_count && !err; ++i) {
        const struct rvn_endless_char *ch = &next_chars[i];
        err = validate_char(ch);
        if (!err && ch->hc_dead) err = E(HC_DEAD);
        if (!err && ch->is_hardcore != next->is_hardcore)
            err = E(MODE_MISMATCH);
        if (!err && ch->unlocked_tier < next->ascension_tier)
            err = E(TIER_LOCKED);
        if (!err && stale_char(ch, stash_ledger, stash_entry(stash_ledger, ch->char_id)))
            err = E(STALE_STASH_SEQ);
        if (!err) err = check_char_ledger(&dirs, ch, 0);
        if (!err && ch->char_claim_seq == UINT64_MAX) err = E(LIMIT);
    }
    free(stash_ledger);

    if (!err) {
        struct record_write records[2u + 2u * RVN_ENDLESS_MAX_SEATS] = {0};
        struct char_ledger char_ledgers[RVN_ENDLESS_MAX_SEATS];
        next->world_claim_seq = ++ledger.seq;
        ledger.uber_portal_open = next->uber_portal_open;
        ledger.uber_bosses_cleared = next->uber_bosses_cleared;
        records[0] = (struct record_write){
            .kind = RECORD_WORLD_LEDGER, .key = next->session_id, .obj = &ledger
        };
        for (size_t i = 0; i < touched_count; ++i) {
            ++next_chars[i].char_claim_seq;
            char_ledgers[i] = (struct char_ledger){
                .char_id = next_chars[i].char_id,
                .last_claim_seq = next_chars[i].char_claim_seq,
                .hc_dead = next_chars[i].hc_dead,
                .is_hardcore = next_chars[i].is_hardcore
            };
            records[i + 1] = (struct record_write){
                .kind = RECORD_CHAR_LEDGER, .key = next_chars[i].char_id,
                .obj = &char_ledgers[i]
            };
            records[1 + touched_count + i] = (struct record_write){
                .kind = RECORD_CHAR, .key = next_chars[i].char_id,
                .obj = &next_chars[i]
            };
        }
        records[count - 1] = (struct record_write){
            .kind = RECORD_SESSION, .key = next->session_id, .obj = next
        };
        int committed;
        err = write_records(&dirs, records, count, &committed);
        if (!err || committed) {
            s->world_claim_seq = next->world_claim_seq;
            for (size_t i = 0; i < touched_count; ++i)
                touched_chars[i].char_claim_seq = next_chars[i].char_claim_seq;
        }
    }
    release_io_dirs(&dirs);
    free(next_chars);
    free(ses_disk);
    free(next);
    return err;
}

enum rvn_endless_err rvn_endless_session_load(const char *save_root,
    uint64_t session_id, const struct rvn_endless_manifest *current_manifest,
    struct rvn_endless_session *out, char *diag, size_t diag_cap)
{
    if (diag && diag_cap) diag[0] = '\0';
    if (!current_manifest)
        return diagnostic(E(ARG), diag, diag_cap, "current manifest is required");
    if (!save_root || !*save_root || !out)
        return diagnostic(E(ARG), diag, diag_cap, NULL);
    struct rvn_endless_session *tmp = calloc(1, sizeof *tmp);
    if (!tmp) return diagnostic(E(OOM), diag, diag_cap, NULL);

    struct io_dirs dirs;
    enum rvn_endless_err err = acquire_io_dirs(save_root, 0, &dirs);
    if (!err) err = read_record(&dirs, RECORD_SESSION,
                                           session_id, tmp, NULL);
    if (!err && tmp->is_ranked) err = E(RANKED_FORBIDDEN);
    if (!err && tmp->session_id != session_id) err = E(WORLD_ROLLBACK);
    if (!err) {
        struct world_ledger ledger = {0};
        int ledger_missing = 0;
        err = read_record(&dirs, RECORD_WORLD_LEDGER, session_id, &ledger, &ledger_missing);
        if (ledger_missing || (!err && !world_ledger_matches(&ledger, tmp)))
            err = E(WORLD_ROLLBACK);
    }
    if (!err)
        err = rvn_endless_manifest_verify(&tmp->manifest, current_manifest,
                                          diag, diag_cap);
    if (!err) err = validate_session_roster(&dirs, tmp, 1);
    if (!err) *out = *tmp;
    release_io_dirs(&dirs);
    free(tmp);
    if (err && diag && diag_cap && !diag[0])
        diagnostic(err, diag, diag_cap, NULL);
    return err;
}
