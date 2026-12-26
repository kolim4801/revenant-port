#include "render/sprite.h"

#include <stdlib.h>
#include <string.h>

#include "fmt/cgsr.h"

#define SPRITE_POS_BUCKETS 8192u
#define SPRITE_NEG_BUCKETS 2048u
#define SPRITE_TOMBSTONE UINT32_MAX

enum { SPRITE_NEG_PERM = 0, SPRITE_NEG_BUDGET = 1, SPRITE_NEG_DEFER_FRAME = 2 };

struct sprite_entry {
    const struct rvn_vfs *vfs;
    uint32_t vfs_mounts;
    char path[RVN_SPRITE_PATH_MAX];
    struct rvn_sprite sprite;
    size_t bytes;
    size_t needed_bytes;
    uint64_t pinned_epoch;
    uint64_t get_epoch;
    enum rvn_sprite_err neg_err;
    uint8_t neg_kind;
    uint32_t hash, prev, next;
};

struct sprite_pool {
    /* Index zero denotes an empty bucket or a list endpoint. */
    struct sprite_entry *entries;
    uint32_t *buckets;
    uint32_t max_entries, bucket_count;
    uint32_t head, tail, free_head, tombstones;
};

struct reserve_miss {
    const struct rvn_vfs *vfs;
    uint32_t vfs_mounts;
    size_t px_bytes;
    uint8_t active;
    char path[RVN_SPRITE_PATH_MAX];
};

struct rvn_sprite_cache {
    struct sprite_pool pos, neg;
    struct sprite_entry pos_entries[RVN_SPRITE_MAX_ENTRIES + 1u];
    uint32_t pos_buckets[SPRITE_POS_BUCKETS];
    struct sprite_entry neg_entries[RVN_SPRITE_MAX_NEG_ENTRIES + 1u];
    uint32_t neg_buckets[SPRITE_NEG_BUCKETS];
    uint64_t frame_epoch;
    uint64_t pin_epoch;
    uint64_t reserve_epoch;
    size_t reserved_miss_bytes;
    uint32_t reserved_miss_entries;
    uint64_t reserve_bucket_epoch[SPRITE_POS_BUCKETS];
    uint32_t reserve_bucket_item[SPRITE_POS_BUCKETS];
    uint32_t reserve_bucket_miss_idx[SPRITE_POS_BUCKETS];
    uint32_t reserve_bucket_hash[SPRITE_POS_BUCKETS];
    struct reserve_miss *reserve_misses;
    uint32_t reserve_miss_count, reserve_miss_cap;
    uint32_t pinned_entries;
    uint32_t get_pinned_entries;
    uint32_t assemble_cursor[2];
    uint32_t assemble_near_cursor;
    uint32_t prefetch_cursor[2];
    uint32_t prefetch_near_cursor;
    uint32_t *vis_items;
    uint32_t vis_cap;
    uint32_t *cand_items;
    size_t cand_cap;
    size_t pinned_bytes;
    size_t get_pinned_bytes;
    struct rvn_sprite_cache_stats stats;
    uint8_t assemble_near_first;
    uint8_t reserve_failed;
    uint8_t prepare_active, reserve_oom;
};

static void remove_pos_entry(struct rvn_sprite_cache *cache, uint32_t id);

const char *rvn_sprite_strerror(enum rvn_sprite_err err)
{
    switch (err) {
    case RVN_SPRITE_OK: return "success";
    case RVN_SPRITE_ERR_ARG: return "invalid argument";
    case RVN_SPRITE_ERR_OOM: return "out of memory";
    case RVN_SPRITE_ERR_VFS: return "sprite read failed";
    case RVN_SPRITE_ERR_FORMAT: return "invalid sprite format";
    case RVN_SPRITE_ERR_UNSUPPORTED: return "unsupported sprite resource";
    case RVN_SPRITE_ERR_BUDGET: return "sprite cache budget exceeded";
    }
    return "unknown sprite error";
}

static void init_pool(struct sprite_pool *pool, struct sprite_entry *entries,
                      uint32_t *buckets, uint32_t max_entries, uint32_t bucket_count)
{
    *pool = (struct sprite_pool){
        .entries = entries, .buckets = buckets,
        .max_entries = max_entries, .bucket_count = bucket_count, .free_head = 1
    };
    for (uint32_t i = 1; i < pool->max_entries; ++i)
        pool->entries[i].next = i + 1;
}

struct rvn_sprite_cache *rvn_sprite_cache_create(size_t budget_bytes)
{
    if (!budget_bytes || budget_bytes > RVN_SPRITE_MAX_BUDGET_BYTES)
        return NULL;
    struct rvn_sprite_cache *cache = calloc(1, sizeof(*cache));
    if (!cache)
        return NULL;

    cache->stats.budget_bytes = budget_bytes;
    cache->frame_epoch = 1;
    cache->pin_epoch = 1;
    init_pool(&cache->pos, cache->pos_entries, cache->pos_buckets,
              RVN_SPRITE_MAX_ENTRIES, SPRITE_POS_BUCKETS);
    init_pool(&cache->neg, cache->neg_entries, cache->neg_buckets,
              RVN_SPRITE_MAX_NEG_ENTRIES, SPRITE_NEG_BUCKETS);
    return cache;
}

void rvn_sprite_cache_destroy(struct rvn_sprite_cache *cache)
{
    if (!cache)
        return;
    for (uint32_t i = cache->pos.head; i; i = cache->pos.entries[i].next) {
        free((void *)cache->pos.entries[i].sprite.rgba);
        free((void *)cache->pos.entries[i].sprite.zbuf);
    }
    free(cache->vis_items);
    free(cache->cand_items);
    free(cache->reserve_misses);
    free(cache);
}

static int is_pos_pinned(const struct rvn_sprite_cache *cache, const struct sprite_entry *entry)
{
    return entry->pinned_epoch == cache->pin_epoch || entry->get_epoch == cache->frame_epoch;
}

static void unpin_pos_all(struct rvn_sprite_cache *cache)
{
    cache->pinned_entries = cache->get_pinned_entries;
    cache->pinned_bytes = cache->get_pinned_bytes;
    cache->reserved_miss_bytes = 0;
    cache->reserved_miss_entries = 0;
    cache->reserve_failed = 0;
    cache->prepare_active = 0;
    cache->reserve_miss_count = 0;
    cache->reserve_oom = 0;
    if (cache->pin_epoch == UINT64_MAX) {
        for (uint32_t i = 1; i <= cache->pos.max_entries; ++i)
            cache->pos.entries[i].pinned_epoch = 0;
        cache->pin_epoch = 1;
    } else {
        ++cache->pin_epoch;
    }
}

void rvn_sprite_cache_begin_frame(struct rvn_sprite_cache *cache)
{
    if (!cache)
        return;
    if (cache->frame_epoch == UINT64_MAX) {
        for (uint32_t i = 1; i <= cache->pos.max_entries; ++i)
            cache->pos.entries[i].get_epoch = 0;
        for (uint32_t i = 1; i <= cache->neg.max_entries; ++i)
            cache->neg.entries[i].pinned_epoch = 0;
        cache->frame_epoch = 1;
    } else {
        ++cache->frame_epoch;
    }
    cache->get_pinned_entries = 0;
    cache->get_pinned_bytes = 0;
    unpin_pos_all(cache);
}

size_t rvn_sprite_cache_trim(struct rvn_sprite_cache *cache, size_t max_used_bytes)
{
    if (!cache)
        return 0;
    for (uint32_t id = cache->pos.tail; id && cache->stats.used_bytes > max_used_bytes;) {
        uint32_t prev = cache->pos.entries[id].prev;
        if (!is_pos_pinned(cache, &cache->pos.entries[id])) {
            remove_pos_entry(cache, id);
            ++cache->stats.evictions;
        }
        id = prev;
    }
    return cache->stats.used_bytes;
}

int rvn_sprite_cache_stats(const struct rvn_sprite_cache *cache,
                           struct rvn_sprite_cache_stats *out)
{
    if (!cache || !out)
        return -1;
    *out = cache->stats;
    return 0;
}

static unsigned char fold_vfs_ch(unsigned char c)
{
    if (c >= 'A' && c <= 'Z')
        return (unsigned char)(c + ('a' - 'A'));
    return c == '\\' ? '/' : c;
}

static uint32_t normalize_path(const struct rvn_vfs *vfs,
                               const char *path, size_t len, char *key)
{
    uint32_t hash = UINT32_C(2166136261);
    for (uintptr_t ptr = (uintptr_t)vfs; ptr; ptr >>= 8)
        hash = (hash ^ (uint8_t)ptr) * UINT32_C(16777619);
    /* rvn_vfs snapshots file metadata per mount, so readable content changes
     * only when overlay mounts increase mount_count. */
    for (uint32_t mc = vfs->mount_count; mc; mc >>= 8)
        hash = (hash ^ (uint8_t)mc) * UINT32_C(16777619);
    for (size_t i = 0; i < len; ++i) {
        unsigned char ch = fold_vfs_ch((unsigned char)path[i]);
        key[i] = (char)ch;
        hash = (hash ^ ch) * UINT32_C(16777619);
    }
    key[len] = '\0';
    return hash;
}

/* Find the matching bucket or the first available bucket in its probe chain. */
static uint32_t find_bucket(const struct sprite_pool *pool,
                            const struct rvn_vfs *vfs, uint32_t vfs_mounts,
                            const char *key, uint32_t hash)
{
    uint32_t bucket = hash & (pool->bucket_count - 1u);
    uint32_t first_tombstone = pool->bucket_count;
    while (pool->buckets[bucket]) {
        uint32_t id = pool->buckets[bucket];
        if (id == SPRITE_TOMBSTONE) {
            if (first_tombstone == pool->bucket_count)
                first_tombstone = bucket;
        } else if (pool->entries[id].hash == hash &&
                   pool->entries[id].vfs == vfs &&
                   pool->entries[id].vfs_mounts == vfs_mounts &&
                   strcmp(pool->entries[id].path, key) == 0) {
            return bucket;
        }
        bucket = (bucket + 1u) & (pool->bucket_count - 1u);
    }
    return first_tombstone == pool->bucket_count ? bucket : first_tombstone;
}

static int path_matches_norm(const char *a, const char *b)
{
    while (*a && *b) {
        if (fold_vfs_ch((unsigned char)*a) != fold_vfs_ch((unsigned char)*b))
            return 0;
        ++a;
        ++b;
    }
    return *a == *b;
}

static void bound_set_path(struct rvn_sprite_bound *b, const char *path)
{
    size_t len = path ? strlen(path) : 0;
    b->path_overlong = len >= RVN_SPRITE_PATH_MAX;
    if (b->path_overlong)
        len = 0;
    for (size_t i = 0; i < len; ++i)
        b->path[i] = (char)fold_vfs_ch((unsigned char)path[i]);
    b->path[len] = '\0';
}

static void bound_set_ok(struct rvn_sprite_bound *b, const struct rvn_vfs *vfs,
                         const char *path, const struct rvn_sprite *sp)
{
    *b = (struct rvn_sprite_bound){
        .state = 1, .w = sp->w, .h = sp->h, .regx = sp->regx, .regy = sp->regy,
        .regz = sp->regz, .has_zbuf = sp->has_zbuf,
        .vfs = vfs, .vfs_mounts = vfs->mount_count
    };
    bound_set_path(b, path);
}

static uint64_t bound_pixel_bytes(const struct rvn_sprite_bound *b)
{
    return (uint64_t)b->w * (uint64_t)b->h * (b->has_zbuf ? 6u : 4u);
}

static void bound_set_fail(struct rvn_sprite_bound *b, const struct rvn_vfs *vfs,
                           const char *path, size_t fail_budget)
{
    *b = (struct rvn_sprite_bound){
        .state = 2, .vfs = vfs, .vfs_mounts = vfs->mount_count, .fail_budget = fail_budget
    };
    bound_set_path(b, path);
}

/* rvn_vfs rejects in-place edits with RVN_VFS_ERR_IO, so (vfs, vfs->mount_count)
 * uniquely identifies the immutable snapshot for a mounted path. */
static int bound_valid_for(const struct rvn_sprite_bound *b,
                           const struct rvn_vfs *vfs, const char *path,
                           size_t budget_bytes)
{
    if (b->vfs != vfs || b->vfs_mounts != vfs->mount_count)
        return 0;
    if (b->state == 2 && b->fail_budget != 0 && budget_bytes > b->fail_budget)
        return 0;
    if (!path || !*path)
        return !b->path_overlong && b->path[0] == '\0';
    if (b->path_overlong)
        return strlen(path) >= RVN_SPRITE_PATH_MAX;
    return path_matches_norm(path, b->path);
}

static void reserve_reset(struct rvn_sprite_cache *cache)
{
    cache->reserved_miss_bytes = 0;
    cache->reserved_miss_entries = 0;
    cache->reserve_failed = 0;
    cache->prepare_active = 0;
    cache->reserve_miss_count = 0;
    cache->reserve_oom = 0;
    if (++cache->reserve_epoch == 0) {
        memset(cache->reserve_bucket_epoch, 0, sizeof cache->reserve_bucket_epoch);
        cache->reserve_epoch = 1;
    }
}

static void release_miss_reservation(struct rvn_sprite_cache *cache,
                                     size_t est_bytes, int failed)
{
    if (cache->reserved_miss_entries > 0)
        --cache->reserved_miss_entries;
    cache->reserved_miss_bytes = cache->reserved_miss_bytes > est_bytes
        ? cache->reserved_miss_bytes - est_bytes : 0;
    if (failed)
        cache->reserve_failed = 1;
}

static uint32_t reserve_find_slot(const struct rvn_sprite_cache *cache,
                                  const struct rvn_vfs *vfs,
                                  const struct rvn_sprite_placement *items,
                                  const char *key, uint32_t hash, int *found)
{
    const uint32_t mask = SPRITE_POS_BUCKETS - 1u;
    uint32_t idx = hash & mask;
    for (;;) {
        if (cache->reserve_bucket_epoch[idx] != cache->reserve_epoch) {
            *found = 0;
            return idx;
        }
        if (cache->reserve_bucket_hash[idx] == hash) {
            const char *p = items[cache->reserve_bucket_item[idx]].imagery;
            size_t len = strlen(p);
            if (len < RVN_SPRITE_PATH_MAX) {
                char k[RVN_SPRITE_PATH_MAX];
                normalize_path(vfs, p, len, k);
                if (strcmp(k, key) == 0) {
                    *found = 1;
                    return idx;
                }
            }
        }
        idx = (idx + 1u) & mask;
    }
}

static uint32_t record_reserve_miss(struct rvn_sprite_cache *cache,
                                    const struct rvn_vfs *vfs,
                                    const char *key, size_t px_bytes)
{
    if (cache->reserve_miss_count >= RVN_SPRITE_MAX_ENTRIES) {
        cache->reserve_oom = 1;
        return 0;
    }
    if (cache->reserve_miss_count == cache->reserve_miss_cap) {
        size_t new_cap = cache->reserve_miss_cap ? cache->reserve_miss_cap * 2u : 64u;
        if (new_cap > RVN_SPRITE_MAX_ENTRIES)
            new_cap = RVN_SPRITE_MAX_ENTRIES;
        if (SIZE_MAX / new_cap < sizeof(*cache->reserve_misses)) {
            cache->reserve_oom = 1;
            return 0;
        }
        struct reserve_miss *misses = realloc(cache->reserve_misses,
                                             new_cap * sizeof(*misses));
        if (!misses) {
            cache->reserve_oom = 1;
            return 0;
        }
        cache->reserve_misses = misses;
        cache->reserve_miss_cap = (uint32_t)new_cap;
    }
    struct reserve_miss *rm = &cache->reserve_misses[cache->reserve_miss_count];
    *rm = (struct reserve_miss){
        .vfs = vfs, .vfs_mounts = vfs->mount_count, .px_bytes = px_bytes, .active = 1
    };
    strcpy(rm->path, key);
    return ++cache->reserve_miss_count;
}

static struct reserve_miss *reserve_find_miss(struct rvn_sprite_cache *cache,
                                              const struct rvn_vfs *vfs,
                                              const char *key, uint32_t hash)
{
    const uint32_t mask = SPRITE_POS_BUCKETS - 1u;
    uint32_t idx = hash & mask;
    while (cache->reserve_bucket_epoch[idx] == cache->reserve_epoch) {
        uint32_t mid = cache->reserve_bucket_miss_idx[idx];
        if (mid > 0 && mid <= cache->reserve_miss_count &&
            cache->reserve_bucket_hash[idx] == hash) {
            struct reserve_miss *rm = &cache->reserve_misses[mid - 1u];
            if (rm->vfs == vfs && rm->vfs_mounts == vfs->mount_count &&
                strcmp(rm->path, key) == 0)
                return rm;
        }
        idx = (idx + 1u) & mask;
    }
    return NULL;
}

static int consume_reserve_miss(struct rvn_sprite_cache *cache,
                                const struct rvn_vfs *vfs, const char *key,
                                uint32_t hash, int failed)
{
    if (!cache->prepare_active)
        return 0;
    struct reserve_miss *rm = reserve_find_miss(cache, vfs, key, hash);
    if (rm && rm->active) {
        rm->active = 0;
        release_miss_reservation(cache, rm->px_bytes, failed);
        return 1;
    }
    return 0;
}

static void rebuild_index(struct sprite_pool *pool)
{
    memset(pool->buckets, 0, pool->bucket_count * sizeof(*pool->buckets));
    pool->tombstones = 0;
    for (uint32_t id = pool->head; id; id = pool->entries[id].next) {
        const struct sprite_entry *entry = &pool->entries[id];
        pool->buckets[find_bucket(pool, entry->vfs, entry->vfs_mounts,
                                  entry->path, entry->hash)] = id;
    }
}

static void unlink_entry(struct sprite_pool *pool, uint32_t id)
{
    const struct sprite_entry *entry = &pool->entries[id];
    if (entry->prev)
        pool->entries[entry->prev].next = entry->next;
    else
        pool->head = entry->next;
    if (entry->next)
        pool->entries[entry->next].prev = entry->prev;
    else
        pool->tail = entry->prev;
}

static void push_mru(struct sprite_pool *pool, uint32_t id)
{
    pool->entries[id].prev = 0;
    pool->entries[id].next = pool->head;
    if (pool->head)
        pool->entries[pool->head].prev = id;
    else
        pool->tail = id;
    pool->head = id;
}

static void remove_pool_entry(struct sprite_pool *pool, uint32_t id)
{
    struct sprite_entry *entry = &pool->entries[id];
    uint32_t bucket = find_bucket(pool, entry->vfs, entry->vfs_mounts,
                                  entry->path, entry->hash);
    pool->buckets[bucket] = SPRITE_TOMBSTONE;
    ++pool->tombstones;
    unlink_entry(pool, id);
    entry->next = pool->free_head;
    pool->free_head = id;
}

static void remove_pos_entry(struct rvn_sprite_cache *cache, uint32_t id)
{
    const struct sprite_entry *entry = &cache->pos.entries[id];
    if (is_pos_pinned(cache, entry)) {
        --cache->pinned_entries;
        cache->pinned_bytes -= entry->bytes;
    }
    if (entry->get_epoch == cache->frame_epoch) {
        --cache->get_pinned_entries;
        cache->get_pinned_bytes -= entry->bytes;
    }
    free((void *)entry->sprite.rgba);
    free((void *)entry->sprite.zbuf);
    cache->stats.used_bytes -= entry->bytes;
    --cache->stats.entries;
    remove_pool_entry(&cache->pos, id);
}

static void remove_neg_entry(struct rvn_sprite_cache *cache, uint32_t id)
{
    --cache->stats.neg_entries;
    --cache->stats.entries;
    remove_pool_entry(&cache->neg, id);
}

static void pin_pos_entry(struct rvn_sprite_cache *cache, struct sprite_entry *entry)
{
    if (!is_pos_pinned(cache, entry)) {
        ++cache->pinned_entries;
        cache->pinned_bytes += entry->bytes;
    }
    entry->pinned_epoch = cache->pin_epoch;
}

static void pin_pos_get_entry(struct rvn_sprite_cache *cache, struct sprite_entry *entry)
{
    pin_pos_entry(cache, entry);
    if (entry->get_epoch != cache->frame_epoch) {
        entry->get_epoch = cache->frame_epoch;
        ++cache->get_pinned_entries;
        cache->get_pinned_bytes += entry->bytes;
    }
}

static int has_room_for_slot(const struct rvn_sprite_cache *cache)
{
    return cache->pinned_entries < RVN_SPRITE_MAX_ENTRIES;
}

static int has_room_for_bytes(const struct rvn_sprite_cache *cache, size_t bytes)
{
    return bytes <= cache->stats.budget_bytes &&
           bytes <= cache->stats.budget_bytes - cache->pinned_bytes;
}

static void make_room_pos(struct rvn_sprite_cache *cache, size_t bytes)
{
    for (uint32_t id = cache->pos.tail; id && (!cache->pos.free_head ||
         bytes > cache->stats.budget_bytes - cache->stats.used_bytes); ) {
        const struct sprite_entry *entry = &cache->pos.entries[id];
        uint32_t prev = entry->prev;
        if (!is_pos_pinned(cache, entry)) {
            remove_pos_entry(cache, id);
            ++cache->stats.evictions;
        }
        id = prev;
    }
}

static struct sprite_entry *insert_pool_entry(struct sprite_pool *pool,
                                              const struct rvn_vfs *vfs,
                                              const char *key, uint32_t hash)
{
    if (pool->tombstones >= pool->bucket_count / 4u)
        rebuild_index(pool);

    uint32_t id = pool->free_head;
    struct sprite_entry *entry = &pool->entries[id];
    uint32_t bucket = find_bucket(pool, vfs, vfs->mount_count, key, hash);
    if (pool->buckets[bucket] == SPRITE_TOMBSTONE)
        --pool->tombstones;
    pool->buckets[bucket] = id;
    pool->free_head = entry->next;
    strcpy(entry->path, key);
    entry->vfs = vfs;
    entry->vfs_mounts = vfs->mount_count;
    entry->hash = hash;
    push_mru(pool, id);
    return entry;
}

static int insert_pos_entry(struct rvn_sprite_cache *cache, const struct rvn_vfs *vfs,
                            const char *key, uint32_t hash, struct rvn_sprite sprite,
                            size_t bytes)
{
    make_room_pos(cache, bytes);
    if (!cache->pos.free_head || bytes > cache->stats.budget_bytes - cache->stats.used_bytes)
        return 0;

    struct sprite_entry *entry = insert_pool_entry(&cache->pos, vfs, key, hash);
    entry->sprite = sprite;
    entry->bytes = bytes;
    entry->needed_bytes = bytes;
    entry->neg_err = RVN_SPRITE_OK;
    entry->neg_kind = SPRITE_NEG_PERM;
    entry->pinned_epoch = 0;
    entry->get_epoch = 0;
    pin_pos_entry(cache, entry);
    ++cache->stats.entries;
    cache->stats.used_bytes += bytes;
    return 1;
}

static void insert_neg_entry(struct rvn_sprite_cache *cache, const struct rvn_vfs *vfs,
                             const char *key, uint32_t hash, enum rvn_sprite_err neg_err,
                             uint8_t neg_kind, size_t needed_bytes)
{
    if (!cache->neg.free_head) {
        remove_neg_entry(cache, cache->neg.tail);
        ++cache->stats.evictions;
    }

    struct sprite_entry *entry = insert_pool_entry(&cache->neg, vfs, key, hash);
    entry->sprite = (struct rvn_sprite){0};
    entry->bytes = 0;
    entry->needed_bytes = needed_bytes;
    entry->neg_err = neg_err;
    entry->neg_kind = neg_kind;
    entry->pinned_epoch = neg_kind == SPRITE_NEG_DEFER_FRAME ? cache->frame_epoch : 0;
    ++cache->stats.entries;
    ++cache->stats.neg_entries;
}

static void add_cold_bytes(size_t *acc, size_t n)
{
    if (acc)
        *acc = n > SIZE_MAX - *acc ? SIZE_MAX : *acc + n;
}

int rvn_sprite_vfs_base_path(const struct rvn_vfs *vfs, const char *path,
                             char out_base[RVN_SPRITE_PATH_MAX])
{
    if (!vfs || !path || !*path || !out_base)
        return -1;
    size_t len = strlen(path);
    if (len >= RVN_SPRITE_PATH_MAX)
        return -1;

    const char *hash = strrchr(path, '#');
    struct rvn_vfs_entry_info st;
    if (hash && rvn_vfs_stat(vfs, path, &st) != RVN_VFS_OK) {
        if (hash == path || !hash[1])
            return -1;
        len = (size_t)(hash - path);
    }
    memmove(out_base, path, len);
    out_base[len] = '\0';
    return 0;
}

struct sprite_selection {
    uint32_t state_idx, frame_idx, bitmap_idx;
    int prefer_anim;
    uint8_t facing;
};

static int parse_selector_index(const char *digits, size_t len, uint32_t *out)
{
    uint32_t value = 0;
    if (!len)
        return -1;
    for (size_t i = 0; i < len; ++i) {
        if (digits[i] < '0' || digits[i] > '9')
            return -1;
        uint32_t digit = (uint32_t)(digits[i] - '0');
        if (value > (UINT32_MAX - digit) / 10u)
            return -1;
        value = value * 10u + digit;
    }
    *out = value;
    return 0;
}

static enum rvn_sprite_err read_cgsr(const struct rvn_vfs *vfs, const char *path,
                                     size_t max_read_bytes, struct rvn_cgsr *c,
                                     struct sprite_selection *sel,
                                     uint8_t *hit_read_limit,
                                     size_t *raw_bytes)
{
    if (raw_bytes)
        *raw_bytes = 0;

    if (hit_read_limit)
        *hit_read_limit = 0;

    char base[RVN_SPRITE_PATH_MAX];
    if (rvn_sprite_vfs_base_path(vfs, path, base) != 0)
        return RVN_SPRITE_ERR_FORMAT;

    *sel = (struct sprite_selection){.facing = 4u};
    char state_name[33] = {0};
    size_t base_len = strlen(base);
    if (path[base_len] == '#') {
        const char *state = path + base_len + 1u;
        const char *at = strchr(state, '@');
        if (at) {
            if (at[1] < '0' || at[1] > '7' || at[2] != '\0')
                return RVN_SPRITE_ERR_FORMAT;
            sel->facing = (uint8_t)(at[1] - '0');
        }
        const char *end = at ? at : state + strlen(state);
        const char *colon = memchr(state, ':', (size_t)(end - state));
        size_t state_len = (size_t)((colon ? colon : end) - state);
        if (!state_len || state_len >= sizeof state_name)
            return RVN_SPRITE_ERR_FORMAT;
        if (strspn(state, "0123456789") == state_len) {
            if (parse_selector_index(state, state_len, &sel->state_idx) != 0)
                return RVN_SPRITE_ERR_FORMAT;
        } else {
            memcpy(state_name, state, state_len);
        }
        if (colon) {
            if (parse_selector_index(colon + 1, (size_t)(end - (colon + 1)),
                                     &sel->frame_idx) != 0)
                return RVN_SPRITE_ERR_FORMAT;
            sel->prefer_anim = 1;
        }
    }

    uint8_t *buf = NULL;
    size_t len = 0;
    enum rvn_vfs_err read_err = rvn_vfs_read(vfs, base, max_read_bytes, &buf, &len);
    if (read_err == RVN_VFS_ERR_LIMIT && max_read_bytes < RVN_CGSR_MAX_BYTES) {
        if (hit_read_limit)
            *hit_read_limit = 1;
        return RVN_SPRITE_ERR_BUDGET;
    }
    if (read_err == RVN_VFS_ERR_OOM)
        return RVN_SPRITE_ERR_OOM;
    if (read_err == RVN_VFS_ERR_ARG)
        return RVN_SPRITE_ERR_ARG;
    /* rvn_vfs_read() returns RVN_VFS_ERR_IO for snapshot-stale loose/zip files
     * until remount. Caching it for (vfs, vfs->mount_count) avoids per-frame
     * retries and allows recovery on overlay mount or remount. */
    if (read_err != RVN_VFS_OK)
        return RVN_SPRITE_ERR_VFS;
    if (raw_bytes)
        *raw_bytes = len;

    rvn_cgsr_init(c);
    enum rvn_cgsr_err err = rvn_cgsr_parse(buf, len, c);
    free(buf);
    if (err != RVN_CGSR_OK)
        return err == RVN_CGSR_ERR_OOM ? RVN_SPRITE_ERR_OOM : RVN_SPRITE_ERR_FORMAT;

    if ((c->kind == RVN_CGSR_KIND_BITMAPS || c->kind == RVN_CGSR_KIND_MODEL3D) &&
        state_name[0] && !rvn_cgsr_find_state(c, state_name, &sel->state_idx)) {
        int found = 0;
        if (c->kind == RVN_CGSR_KIND_MODEL3D) {
            static const char *const aliases[] = {
                "walk", "idle", "still", "wait", "stand", "combat"
            };
            for (size_t i = 0; i < sizeof aliases / sizeof aliases[0]; ++i) {
                if (rvn_cgsr_find_state(c, aliases[i], &sel->state_idx)) {
                    found = 1;
                    break;
                }
            }
            if (!found && c->state_count > 0u) {
                sel->state_idx = 0u;
                found = 1;
            }
        }
        if (!found) {
            rvn_cgsr_free(c);
            return RVN_SPRITE_ERR_FORMAT;
        }
    }
    return RVN_SPRITE_OK;
}

static enum rvn_sprite_err sprite_cgsr_err(enum rvn_cgsr_err err)
{
    switch (err) {
    case RVN_CGSR_OK: return RVN_SPRITE_OK;
    case RVN_CGSR_ERR_UNSUPPORTED: return RVN_SPRITE_ERR_UNSUPPORTED;
    case RVN_CGSR_ERR_OOM: return RVN_SPRITE_ERR_OOM;
    default: return RVN_SPRITE_ERR_FORMAT;
    }
}

static enum rvn_sprite_err extract_sprite_dims(const struct rvn_cgsr *c,
                                              struct sprite_selection *sel,
                                              struct rvn_sprite *out,
                                              uint64_t *needed_bytes)
{
    enum rvn_cgsr_err err;
    struct rvn_sprite meta = {0};
    switch (c->kind) {
    case RVN_CGSR_KIND_BITMAPS:
        err = rvn_cgsr_i2d_resolve_z(c, sel->state_idx, sel->frame_idx, sel->prefer_anim,
                                     &sel->bitmap_idx, &meta.regx, &meta.regy, &meta.regz);
        if (err == RVN_CGSR_OK) {
            meta.w = c->bitmaps[sel->bitmap_idx].width;
            meta.h = c->bitmaps[sel->bitmap_idx].height;
        }
        break;
    case RVN_CGSR_KIND_MODEL3D:
        err = rvn_cgsr_i3d_metrics(c, sel->state_idx, &meta.w, &meta.h,
                                   &meta.regx, &meta.regy);
        break;
    default:
        return RVN_SPRITE_ERR_UNSUPPORTED;
    }
    if (err != RVN_CGSR_OK)
        return sprite_cgsr_err(err);
    meta.has_zbuf = (c->kind == RVN_CGSR_KIND_BITMAPS &&
                     c->bitmaps[sel->bitmap_idx].zbuf_size > 0u) ? 1u : 0u;
    *out = meta;
    if (!out->w || !out->h || out->w > RVN_CGSR_MAX_DIM || out->h > RVN_CGSR_MAX_DIM ||
        out->w > RVN_SCENE_MAX_SPRITE_DIM || out->h > RVN_SCENE_MAX_SPRITE_DIM ||
        out->regx < -RVN_SPRITE_MAX_REG || out->regx > RVN_SPRITE_MAX_REG ||
        out->regy < -RVN_SPRITE_MAX_REG || out->regy > RVN_SPRITE_MAX_REG)
        return RVN_SPRITE_ERR_FORMAT;

    uint64_t pixels = (uint64_t)out->w * out->h;
    uint64_t bpp = meta.has_zbuf ? 6u : 4u;
    if (pixels > UINT64_MAX / bpp)
        return RVN_SPRITE_ERR_BUDGET;
    *needed_bytes = pixels * bpp;
    return RVN_SPRITE_OK;
}

static enum rvn_sprite_err validate_cgsr_payload(const struct rvn_cgsr *c,
                                                  const struct sprite_selection *sel)
{
    /* Model metrics already inspect the model payload. */
    if (c->kind == RVN_CGSR_KIND_MODEL3D)
        return RVN_SPRITE_OK;
    return sprite_cgsr_err(rvn_cgsr_validate_rgba(c, sel->bitmap_idx));
}

static enum rvn_cgsr_err decode_cgsr_payload(const struct rvn_cgsr *c,
                                             const struct sprite_selection *sel,
                                             uint8_t *rgba, size_t bytes)
{
    if (c->kind == RVN_CGSR_KIND_MODEL3D)
        return rvn_cgsr_i3d_decode_rgba_facing_into(c, sel->state_idx, sel->frame_idx,
                                                   sel->facing, rgba, bytes);
    return rvn_cgsr_decode_rgba_into(c, sel->bitmap_idx, rgba, bytes);
}

enum rvn_sprite_err rvn_sprite_probe_vfs(const struct rvn_vfs *vfs,
                                         const char *path, struct rvn_sprite *out)
{
    if (!vfs || !path || !*path || !out)
        return RVN_SPRITE_ERR_ARG;
    if (strlen(path) >= RVN_SPRITE_PATH_MAX)
        return RVN_SPRITE_ERR_ARG;

    struct rvn_cgsr c;
    struct sprite_selection sel;
    enum rvn_sprite_err err = read_cgsr(vfs, path, RVN_CGSR_MAX_BYTES, &c, &sel, NULL, NULL);
    if (err != RVN_SPRITE_OK)
        return err;
    uint64_t needed_bytes;
    err = extract_sprite_dims(&c, &sel, out, &needed_bytes);
    if (err == RVN_SPRITE_OK)
        err = validate_cgsr_payload(&c, &sel);
    rvn_cgsr_free(&c);
    return err;
}

enum rvn_sprite_err rvn_sprite_bound_probe(const struct rvn_vfs *vfs,
                                           const char *path,
                                           size_t budget_bytes,
                                           struct rvn_sprite_bound *out)
{
    if (!vfs || !out || budget_bytes == 0)
        return RVN_SPRITE_ERR_ARG;
    if (!path || !path[0] || strlen(path) >= RVN_SPRITE_PATH_MAX) {
        bound_set_fail(out, vfs, path, 0);
        return RVN_SPRITE_OK;
    }

    struct rvn_cgsr c;
    struct sprite_selection sel;
    enum rvn_sprite_err err = read_cgsr(vfs, path, RVN_CGSR_MAX_BYTES, &c, &sel, NULL, NULL);
    if (err == RVN_SPRITE_ERR_OOM)
        return err;
    if (err != RVN_SPRITE_OK) {
        bound_set_fail(out, vfs, path, 0);
        return RVN_SPRITE_OK;
    }

    struct rvn_sprite meta;
    uint64_t needed_bytes;
    err = extract_sprite_dims(&c, &sel, &meta, &needed_bytes);
    if (err != RVN_SPRITE_OK || needed_bytes > budget_bytes) {
        rvn_cgsr_free(&c);
        bound_set_fail(out, vfs, path, (err == RVN_SPRITE_OK && needed_bytes > 0 &&
                            needed_bytes <= SIZE_MAX) ? (size_t)(needed_bytes - 1u) : 0);
        return RVN_SPRITE_OK;
    }

    err = validate_cgsr_payload(&c, &sel);
    rvn_cgsr_free(&c);
    if (err == RVN_SPRITE_ERR_OOM)
        return RVN_SPRITE_ERR_OOM;
    if (err == RVN_SPRITE_OK) {
        bound_set_ok(out, vfs, path, &meta);
    } else {
        bound_set_fail(out, vfs, path, 0);
    }
    return RVN_SPRITE_OK;
}

static uint8_t *steal_lru_pos_buffer(struct rvn_sprite_cache *cache,
                                     size_t needed_bytes)
{
    for (uint32_t id = cache->pos.tail; id; id = cache->pos.entries[id].prev) {
        struct sprite_entry *entry = &cache->pos.entries[id];
        if (!is_pos_pinned(cache, entry)) {
            if (!entry->sprite.zbuf && entry->bytes == needed_bytes) {
                uint8_t *buf = (uint8_t *)entry->sprite.rgba;
                entry->sprite.rgba = NULL;
                remove_pos_entry(cache, id);
                ++cache->stats.evictions;
                return buf;
            }
            break;
        }
    }
    return NULL;
}

static enum rvn_sprite_err decode_parsed_sprite(
    struct rvn_sprite_cache *cache, const struct rvn_cgsr *c,
    const struct sprite_selection *sel,
    const struct rvn_sprite *meta, size_t needed_bytes,
    struct rvn_sprite *sprite, size_t *bytes,
    uint8_t *transient_budget, size_t *needed_out)
{
    if (!has_room_for_bytes(cache, needed_bytes)) {
        *transient_budget = 1;
        *needed_out = needed_bytes;
        return RVN_SPRITE_ERR_BUDGET;
    }

    const int need_evict = !cache->pos.free_head ||
        needed_bytes > cache->stats.budget_bytes - cache->stats.used_bytes;
    const size_t pixels = (size_t)meta->w * meta->h;
    const size_t rgba_bytes = pixels * 4u;
    uint8_t *rgba = NULL;
    if (!need_evict) {
        rgba = calloc(1, rgba_bytes);
        if (!rgba)
            return RVN_SPRITE_ERR_OOM;
    } else {
        enum rvn_sprite_err v_err = validate_cgsr_payload(c, sel);
        if (v_err != RVN_SPRITE_OK)
            return v_err;
        rgba = steal_lru_pos_buffer(cache, rgba_bytes);
        if (!rgba) {
            /* Evict unpinned entries before allocating so live RGBA stays strictly
             * within budget_bytes; shedding unpinned entries on OOM is deliberate. */
            make_room_pos(cache, needed_bytes);
            rgba = calloc(1, rgba_bytes);
            if (!rgba)
                return RVN_SPRITE_ERR_OOM;
        }
    }

    if (meta->has_zbuf && need_evict)
        make_room_pos(cache, needed_bytes);

    enum rvn_cgsr_err err = decode_cgsr_payload(c, sel, rgba, rgba_bytes);
    if (err == RVN_CGSR_OK) {
        uint16_t *zbuf = NULL;
        if (meta->has_zbuf) {
            zbuf = malloc(pixels * sizeof(uint16_t));
            if (!zbuf) {
                free(rgba);
                return RVN_SPRITE_ERR_OOM;
            }
            enum rvn_cgsr_err z_err = rvn_cgsr_decode_zbuf_into(c, sel->bitmap_idx,
                                                                zbuf, pixels);
            if (z_err != RVN_CGSR_OK) {
                free(zbuf);
                zbuf = NULL;
                if (z_err == RVN_CGSR_ERR_OOM) {
                    free(rgba);
                    return RVN_SPRITE_ERR_OOM;
                }
            }
        }
        *sprite = *meta;
        sprite->rgba = rgba;
        sprite->zbuf = zbuf;
        sprite->has_zbuf = zbuf != NULL;
        *bytes = rgba_bytes + (zbuf ? pixels * 2u : 0u);
        *needed_out = needed_bytes;
        return RVN_SPRITE_OK;
    }

    free(rgba);
    if (err == RVN_CGSR_ERR_OOM)
        return RVN_SPRITE_ERR_OOM;
    if (err == RVN_CGSR_ERR_UNSUPPORTED)
        return RVN_SPRITE_ERR_UNSUPPORTED;
    return RVN_SPRITE_ERR_FORMAT;
}

static enum rvn_sprite_err load_sprite(struct rvn_sprite_cache *cache,
                                      const struct rvn_vfs *vfs, const char *path,
                                      struct rvn_sprite *sprite, size_t *bytes,
                                      uint8_t *transient_budget, size_t *needed_out)
{
    struct rvn_cgsr c;
    struct sprite_selection sel;
    enum rvn_sprite_err err = read_cgsr(vfs, path, RVN_CGSR_MAX_BYTES, &c, &sel, NULL, NULL);
    if (err != RVN_SPRITE_OK)
        return err;

    struct rvn_sprite meta;
    uint64_t needed_bytes;
    err = extract_sprite_dims(&c, &sel, &meta, &needed_bytes);
    if (err == RVN_SPRITE_OK) {
        if (needed_bytes > SIZE_MAX || needed_bytes > cache->stats.budget_bytes)
            err = RVN_SPRITE_ERR_BUDGET;
        else
            err = decode_parsed_sprite(cache, &c, &sel, &meta, (size_t)needed_bytes,
                                       sprite, bytes, transient_budget, needed_out);
    }
    rvn_cgsr_free(&c);
    return err;
}

static int cache_lookup_resident(struct rvn_sprite_cache *cache,
                                 const struct rvn_vfs *vfs, const char *path,
                                 uint8_t pin, uint8_t count_hit, struct rvn_sprite *out)
{
    size_t len = strlen(path);
    if (len >= RVN_SPRITE_PATH_MAX)
        return 0;

    char key[RVN_SPRITE_PATH_MAX];
    uint32_t hash = normalize_path(vfs, path, len, key);
    uint32_t id = cache->pos.buckets[find_bucket(&cache->pos, vfs, vfs->mount_count, key, hash)];
    if (!id || id == SPRITE_TOMBSTONE)
        return 0;

    struct sprite_entry *entry = &cache->pos.entries[id];
    unlink_entry(&cache->pos, id);
    push_mru(&cache->pos, id);
    if (pin)
        pin_pos_entry(cache, entry);
    if (count_hit)
        ++cache->stats.hits;
    if (out)
        *out = entry->sprite;
    return 1;
}

static int neg_entry_blocks_load(const struct rvn_sprite_cache *cache,
                                 const struct sprite_entry *entry)
{
    return entry->neg_kind == SPRITE_NEG_PERM ||
           (entry->neg_kind == SPRITE_NEG_BUDGET &&
            (!has_room_for_slot(cache) || !has_room_for_bytes(cache, entry->needed_bytes))) ||
           (entry->neg_kind == SPRITE_NEG_DEFER_FRAME &&
            entry->pinned_epoch == cache->frame_epoch);
}

enum rvn_sprite_err rvn_sprite_cache_get(struct rvn_sprite_cache *cache,
                                         const struct rvn_vfs *vfs,
                                         const char *path, struct rvn_sprite *out)
{
    if (!cache || !vfs || !path || !*path || !out)
        return RVN_SPRITE_ERR_ARG;
    size_t len = strlen(path);
    if (len >= RVN_SPRITE_PATH_MAX)
        return RVN_SPRITE_ERR_ARG;

    char key[RVN_SPRITE_PATH_MAX];
    uint32_t hash = normalize_path(vfs, path, len, key);
    uint32_t id = cache->pos.buckets[find_bucket(&cache->pos, vfs, vfs->mount_count, key, hash)];
    if (id && id != SPRITE_TOMBSTONE) {
        struct sprite_entry *entry = &cache->pos.entries[id];
        ++cache->stats.hits;
        unlink_entry(&cache->pos, id);
        push_mru(&cache->pos, id);
        pin_pos_get_entry(cache, entry);
        *out = entry->sprite;
        return RVN_SPRITE_OK;
    }

    id = cache->neg.buckets[find_bucket(&cache->neg, vfs, vfs->mount_count, key, hash)];
    if (id && id != SPRITE_TOMBSTONE) {
        const struct sprite_entry *entry = &cache->neg.entries[id];
        if (neg_entry_blocks_load(cache, entry)) {
            ++cache->stats.hits;
            unlink_entry(&cache->neg, id);
            push_mru(&cache->neg, id);
            return entry->neg_err;
        }
        remove_neg_entry(cache, id);
    }

    ++cache->stats.misses;
    if (!has_room_for_slot(cache))
        return RVN_SPRITE_ERR_BUDGET;

    struct rvn_sprite sprite = {0};
    size_t bytes = 0;
    size_t needed_bytes = 0;
    uint8_t transient_budget = 0;
    enum rvn_sprite_err err = load_sprite(cache, vfs, path, &sprite, &bytes,
                                         &transient_budget, &needed_bytes);
    if (err == RVN_SPRITE_ERR_ARG)
        return err;
    if (err == RVN_SPRITE_ERR_OOM) {
        insert_neg_entry(cache, vfs, key, hash, err, SPRITE_NEG_DEFER_FRAME, 0);
        return err;
    }

    if (err == RVN_SPRITE_OK) {
        if (!insert_pos_entry(cache, vfs, key, hash, sprite, bytes)) {
            free((void *)sprite.rgba);
            free((void *)sprite.zbuf);
            return RVN_SPRITE_ERR_BUDGET;
        }
        pin_pos_get_entry(cache, &cache->pos.entries[cache->pos.head]);
        *out = sprite;
    } else {
        insert_neg_entry(cache, vfs, key, hash, err,
                         transient_budget ? SPRITE_NEG_BUDGET : SPRITE_NEG_PERM, needed_bytes);
        free((void *)sprite.rgba);
        free((void *)sprite.zbuf);
    }
    return err;
}

int rvn_sprite_cache_peek(const struct rvn_sprite_cache *cache,
                          const struct rvn_vfs *vfs,
                          const char *path, struct rvn_sprite *out)
{
    if (!cache || !vfs || !path || !*path)
        return 0;
    size_t len = strlen(path);
    if (len >= RVN_SPRITE_PATH_MAX)
        return 0;

    char key[RVN_SPRITE_PATH_MAX];
    uint32_t hash = normalize_path(vfs, path, len, key);
    uint32_t pos_id = cache->pos.buckets[find_bucket(&cache->pos, vfs, vfs->mount_count, key, hash)];
    if (pos_id && pos_id != SPRITE_TOMBSTONE) {
        if (out)
            *out = cache->pos.entries[pos_id].sprite;
        return 1;
    }
    return 0;
}

static int probe_budget_exhausted(uint32_t cold_loads, uint32_t load_limit,
                                  size_t cold_bytes, size_t byte_limit)
{
    if (cold_loads >= load_limit)
        return 1;
    if (cold_loads > 0 && cold_bytes >= byte_limit)
        return 1;
    return 0;
}

static int64_t sprite_floor_div_pow2(int64_t val, int shift)
{
    return shift == 0 ? val :
        (val < 0 ? -((-(val + 1)) / ((int64_t)1 << shift)) - 1 :
                   val / ((int64_t)1 << shift));
}

struct sprite_view_env {
    int64_t cam_x, cam_y, cam_z, half_w, half_h;
    int64_t min_sx, max_sx, min_sy, max_sy;
    int shift, empty;
};

static struct sprite_view_env sprite_view_env_init(const struct rvn_world_view *v,
                                                   uint32_t vw, uint32_t vh)
{
    uint32_t cx0 = 0, cy0 = 0, cx1 = vw, cy1 = vh;
    if (v->clip_x1 > v->clip_x0 && v->clip_y1 > v->clip_y0) {
        cx0 = v->clip_x0 < vw ? v->clip_x0 : vw;
        cy0 = v->clip_y0 < vh ? v->clip_y0 : vh;
        cx1 = v->clip_x1 < vw ? v->clip_x1 : vw;
        cy1 = v->clip_y1 < vh ? v->clip_y1 : vh;
    }
    if (vw == 0 || vh == 0 || vw > RVN_SCENE_MAX_DIM || vh > RVN_SCENE_MAX_DIM ||
        v->zoom_shift < 0 || v->zoom_shift > 8 || cx0 >= cx1 || cy0 >= cy1)
        return (struct sprite_view_env){.empty = 1};

    const int64_t reg_pad = ((int64_t)RVN_SPRITE_MAX_REG >> v->zoom_shift) + 1;
    const int64_t dim_pad = ((int64_t)(RVN_CGSR_MAX_DIM - 1u) >> v->zoom_shift) + 1;
    return (struct sprite_view_env){
        .cam_x = v->cam_x, .cam_y = v->cam_y, .cam_z = v->cam_z,
        .half_w = (int64_t)(vw / 2u), .half_h = (int64_t)(vh / 2u),
        .min_sx = (int64_t)cx0 - reg_pad - dim_pad,
        .max_sx = (int64_t)cx1 + reg_pad,
        .min_sy = (int64_t)cy0 - reg_pad - dim_pad,
        .max_sy = (int64_t)cy1 + reg_pad,
        .shift = v->zoom_shift, .empty = 0
    };
}

static int placement_within_max_envelope(const struct sprite_view_env *env,
                                         const struct rvn_sprite_placement *it)
{
    if (env->empty)
        return 0;
    const int64_t dx = (int64_t)it->x - env->cam_x;
    const int64_t dy = (int64_t)it->y - env->cam_y;
    const int64_t dz = (int64_t)it->z - env->cam_z;
    const int64_t sx = env->half_w + sprite_floor_div_pow2(dx - dy, env->shift);
    const int64_t sy = env->half_h +
        sprite_floor_div_pow2(sprite_floor_div_pow2(dx + dy, 1) - dz, env->shift);
    return sx > env->min_sx && sx < env->max_sx &&
           sy > env->min_sy && sy < env->max_sy;
}

static int placement_overlaps_near_band(const struct rvn_world_view *view,
                                        uint32_t vw, uint32_t vh,
                                        const struct rvn_sprite_placement *it)
{
    return rvn_world_sprite_overlaps_view(view, vw, vh, it->x, it->y, it->z,
                                          1024u, 1024u, 512, 512);
}

static int placement_overlaps_envelope(const struct rvn_world_view *view,
                                       uint32_t vw, uint32_t vh,
                                       const struct rvn_sprite_placement *it)
{
    const uint32_t envelope = (uint32_t)RVN_CGSR_MAX_DIM +
        2u * (uint32_t)RVN_SPRITE_MAX_REG;
    return rvn_world_sprite_overlaps_view(view, vw, vh, it->x, it->y, it->z,
                                          envelope, envelope,
                                          RVN_SPRITE_MAX_REG, RVN_SPRITE_MAX_REG);
}

#define SPRITE_VIS_BUCKETS 2048u

struct assemble_vis {
    uint32_t vis_count;
    uint32_t drawn_bound;
    uint8_t overflow;
    uint8_t buckets_ready;
    uint32_t bucket_counts[SPRITE_VIS_BUCKETS];
};

static int cand_push(struct rvn_sprite_cache *cache, size_t *cand_count, uint32_t idx)
{
    if (*cand_count == cache->cand_cap) {
        size_t cap = cache->cand_cap ? cache->cand_cap : 256u;
        if (cache->cand_cap) {
            if (cap > SIZE_MAX / 2u)
                return 0;
            cap *= 2u;
        }
        if (cap > SIZE_MAX / sizeof(*cache->cand_items))
            return 0;
        uint32_t *grown = realloc(cache->cand_items, cap * sizeof(*grown));
        if (!grown)
            return 0;
        cache->cand_items = grown;
        cache->cand_cap = cap;
    }
    cache->cand_items[(*cand_count)++] = idx;
    return 1;
}

static void vis_record(struct rvn_sprite_cache *cache, struct assemble_vis *vis,
                       uint32_t idx)
{
    ++vis->vis_count;
    if (vis->overflow)
        return;
    if (vis->vis_count > cache->vis_cap) {
        uint32_t new_cap = cache->vis_cap ? cache->vis_cap : 128u;
        while (new_cap < vis->vis_count) {
            if (new_cap > UINT32_MAX / 2u) {
                vis->overflow = 1;
                return;
            }
            new_cap *= 2u;
        }
        if (SIZE_MAX / new_cap < sizeof(*cache->vis_items)) {
            vis->overflow = 1;
            return;
        }
        uint32_t *grown = realloc(cache->vis_items,
                                  (size_t)new_cap * sizeof(*cache->vis_items));
        if (!grown) {
            vis->overflow = 1;
            return;
        }
        cache->vis_items = grown;
        cache->vis_cap = new_cap;
    }
    cache->vis_items[vis->vis_count - 1u] = idx;
}

static size_t refresh_sprite_cutoff(struct rvn_sprite_cache *cache,
                                    const struct rvn_vfs *vfs,
                                    const struct rvn_world_view *view,
                                    uint32_t vw, uint32_t vh,
                                    const struct rvn_sprite_placement *items,
                                    uint32_t item_count, uint32_t sprite_cap,
                                    size_t prev_cutoff, struct assemble_vis *vis,
                                    const char *loaded_key,
                                    const struct rvn_sprite_bound *loaded_bound)
{
    if (sprite_cap == 0) {
        vis->drawn_bound = 0;
        return 0;
    }
    size_t limit = prev_cutoff < item_count ? prev_cutoff + 1 : item_count;
    size_t scan_count = vis->overflow ? limit : vis->vis_count;
    uint32_t drawn = 0;
    for (size_t k = 0; k < scan_count; ++k) {
        size_t i = vis->overflow ? k : cache->vis_items[k];
        if (i >= limit)
            break;
        struct rvn_sprite_bound *b = items[i].bound;
        const char *path = items[i].imagery;
        if (!b || !path || !*path)
            continue;
        if (b->state != 0 && !bound_valid_for(b, vfs, path, cache->stats.budget_bytes))
            b->state = 0;
        if (b->state == 0 && loaded_key && loaded_bound &&
            rvn_world_sprite_overlaps_view(view, vw, vh,
                                           items[i].x, items[i].y, items[i].z,
                                           loaded_bound->w, loaded_bound->h,
                                           loaded_bound->regx, loaded_bound->regy)) {
            size_t len = strlen(path);
            if (len < RVN_SPRITE_PATH_MAX) {
                char k[RVN_SPRITE_PATH_MAX];
                normalize_path(vfs, path, len, k);
                if (strcmp(k, loaded_key) == 0)
                    *b = *loaded_bound;
            }
        }
        if (b->state == 1 && bound_valid_for(b, vfs, path, cache->stats.budget_bytes) &&
            bound_pixel_bytes(b) <= cache->stats.budget_bytes &&
            rvn_world_sprite_overlaps_view(view, vw, vh,
                                           items[i].x, items[i].y, items[i].z,
                                           b->w, b->h, b->regx, b->regy) &&
            cache_lookup_resident(cache, vfs, path, 0, 0, NULL)) {
            if (++drawn == sprite_cap) {
                vis->drawn_bound = drawn;
                return i;
            }
        }
    }
    vis->drawn_bound = drawn;
    return prev_cutoff;
}

static size_t maybe_refresh_sprite_cutoff(struct rvn_sprite_cache *cache,
                                          const struct rvn_vfs *vfs,
                                          const struct rvn_world_view *view,
                                          uint32_t vw, uint32_t vh,
                                          const struct rvn_sprite_placement *items,
                                          uint32_t item_count, uint32_t sprite_cap,
                                          size_t prev_cutoff, struct assemble_vis *vis,
                                          uint32_t loaded_hash, const char *loaded_key,
                                          const struct rvn_sprite_bound *loaded_bound)
{
    if (!vis || vis->vis_count < sprite_cap)
        return prev_cutoff;
    if (vis->buckets_ready) {
        uint32_t add = vis->bucket_counts[loaded_hash & (SPRITE_VIS_BUCKETS - 1u)];
        vis->drawn_bound = add > UINT32_MAX - vis->drawn_bound
            ? UINT32_MAX : vis->drawn_bound + add;
        if (vis->drawn_bound < sprite_cap)
            return prev_cutoff;
    }
    return refresh_sprite_cutoff(cache, vfs, view, vw, vh, items, item_count,
                                 sprite_cap, prev_cutoff, vis, loaded_key, loaded_bound);
}

static int assemble_probe_pass(struct rvn_sprite_cache *cache,
                               const struct rvn_vfs *vfs,
                               const struct rvn_world_view *view,
                               uint32_t vw, uint32_t vh,
                               const struct rvn_sprite_placement *items,
                               uint32_t item_count, uint32_t sprite_cap,
                               const uint32_t *cand_items, size_t cand_count,
                               size_t *sprite_cutoff, struct assemble_vis *vis,
                               int want_marker_vis, int near_only, uint32_t *cursor,
                               uint32_t *cold_loads, uint32_t load_limit,
                               size_t *cold_bytes, size_t byte_limit,
                               uint32_t *completed)
{
    const struct sprite_view_env env = sprite_view_env_init(view, vw, vh);
    size_t start = *cursor % item_count;
    if (cand_items && cand_count == 0)
        return 0;
    size_t pos = 0, count = cand_items ? cand_count : item_count;
    if (cand_items) {
        while (pos < cand_count && cand_items[pos] < start)
            ++pos;
        if (pos == cand_count)
            pos = 0;
    } else {
        pos = start;
    }
    for (size_t step = 0; step < count; ++step) {
        size_t i = cand_items ? cand_items[pos] : pos;
        if (++pos == count)
            pos = 0;
        const struct rvn_sprite_placement *it = &items[i];
        if (!placement_within_max_envelope(&env, it))
            continue;
        struct rvn_sprite_bound *b = it->bound;
        const char *path = it->imagery;
        if (b && b->state != 0 && !bound_valid_for(b, vfs, path, cache->stats.budget_bytes))
            b->state = 0;
        if (!b || (b->state != 0 && b->state != 1) || !path || !*path)
            continue;
        int marker_vis = rvn_world_marker_overlaps_view(view, vw, vh, it->x, it->y, it->z);
        if (marker_vis != want_marker_vis)
            continue;

        if (!want_marker_vis && near_only && !placement_overlaps_near_band(view, vw, vh, it))
            continue;
        if (b->state == 0 && !marker_vis && !placement_overlaps_envelope(view, vw, vh, it))
            continue;

        int can_claim_slot = i < *sprite_cutoff;
        struct rvn_sprite res_sp;
        if (b->state == 1) {
            uint64_t px = bound_pixel_bytes(b);
            if (px > cache->stats.budget_bytes) {
                bound_set_fail(b, vfs, path, (px > 0 && px <= SIZE_MAX) ? (size_t)(px - 1u) : 0);
                ++(*completed);
                continue;
            }
            if (!can_claim_slot ||
                !rvn_world_sprite_overlaps_view(view, vw, vh, it->x, it->y, it->z,
                                               b->w, b->h, b->regx, b->regy))
                continue;
            if (cache_lookup_resident(cache, vfs, path, 0, 0, &res_sp)) {
                bound_set_ok(b, vfs, path, &res_sp);
                continue;
            }
        }

        size_t len = strlen(path);
        if (len >= RVN_SPRITE_PATH_MAX) {
            bound_set_fail(b, vfs, path, 0);
            ++(*completed);
            continue;
        }
        char key[RVN_SPRITE_PATH_MAX];
        uint32_t hash = normalize_path(vfs, path, len, key);

        struct rvn_sprite sp;
        if (b->state == 0 && cache_lookup_resident(cache, vfs, path, 0, 0, &sp)) {
            bound_set_ok(b, vfs, path, &sp);
            ++(*completed);
            if (can_claim_slot &&
                rvn_world_sprite_overlaps_view(view, vw, vh, it->x, it->y, it->z,
                                               sp.w, sp.h, sp.regx, sp.regy)) {
                cache_lookup_resident(cache, vfs, path, 1, 0, NULL);
                *sprite_cutoff = maybe_refresh_sprite_cutoff(cache, vfs, view, vw, vh,
                                                             items, item_count, sprite_cap,
                                                             *sprite_cutoff, vis, hash, key, b);
            }
            continue;
        }

        uint32_t id = cache->neg.buckets[find_bucket(&cache->neg, vfs, vfs->mount_count, key, hash)];
        const struct sprite_entry *neg = id && id != SPRITE_TOMBSTONE
            ? &cache->neg.entries[id] : NULL;
        const int had_prior_loads = *cold_loads > 0;
        if (neg && neg->neg_kind == SPRITE_NEG_PERM) {
            bound_set_fail(b, vfs, path, (neg->neg_err == RVN_SPRITE_ERR_BUDGET)
                ? cache->stats.budget_bytes : 0);
            ++(*completed);
            continue;
        }
        if (neg && neg->neg_kind == SPRITE_NEG_DEFER_FRAME &&
            neg->pinned_epoch == cache->frame_epoch)
            continue;
        int reserved = 0;
        size_t reserved_px = 0;
        if (b->state == 1) {
            const size_t px_bytes = (size_t)bound_pixel_bytes(b);
            (void)reserve_find_slot(cache, vfs, items, key, hash, &reserved);
            if (!reserved) {
                size_t committed_bytes = cache->pinned_bytes + cache->reserved_miss_bytes;
                uint32_t committed_entries = cache->pinned_entries + cache->reserved_miss_entries;
                if (committed_entries >= RVN_SPRITE_MAX_ENTRIES ||
                    committed_bytes > cache->stats.budget_bytes ||
                    px_bytes > cache->stats.budget_bytes - committed_bytes)
                    continue;
            }
            if (!has_room_for_slot(cache) ||
                (neg && neg_entry_blocks_load(cache, neg)))
                continue;
            if (reserved)
                reserved_px = px_bytes;
        }
        if (probe_budget_exhausted(*cold_loads, load_limit, *cold_bytes, byte_limit)) {
            *cursor = (uint32_t)i;
            return 1;
        }
        size_t read_limit = RVN_CGSR_MAX_BYTES;
        if (had_prior_loads) {
            const size_t rem = byte_limit > *cold_bytes ? byte_limit - *cold_bytes : 0;
            uint64_t est_px = 0;
            if (b->state == 1) {
                est_px = bound_pixel_bytes(b);
                if (est_px > rem) {
                    *cursor = (uint32_t)i;
                    return 1;
                }
            }
            const size_t rem_read = rem - (size_t)est_px;
            if (rem_read < read_limit)
                read_limit = rem_read;
            struct rvn_vfs_entry_info st;
            enum rvn_vfs_err st_err = rvn_vfs_stat(vfs, path, &st);
            if (st_err == RVN_VFS_OK) {
                if (st.size > read_limit) {
                    *cursor = (uint32_t)i;
                    return 1;
                }
            } else if (st_err == RVN_VFS_ERR_NOT_FOUND || st_err == RVN_VFS_ERR_PATH ||
                       st_err == RVN_VFS_ERR_AMBIGUOUS || st_err == RVN_VFS_ERR_ARG ||
                       st_err == RVN_VFS_ERR_UNSUPPORTED) {
                if (neg)
                    remove_neg_entry(cache, id);
                ++(*cold_loads);
                bound_set_fail(b, vfs, path, 0);
                ++(*completed);
                insert_neg_entry(cache, vfs, key, hash, RVN_SPRITE_ERR_VFS, SPRITE_NEG_PERM, 0);
                if (reserved) release_miss_reservation(cache, reserved_px, 1);
                continue;
            } else {
                *cursor = (uint32_t)i;
                return 1;
            }
        }
        if (neg)
            remove_neg_entry(cache, id);
        ++(*cold_loads);

        struct rvn_cgsr c;
        struct sprite_selection sel;
        size_t raw_bytes;
        uint8_t hit_read_limit = 0;
        enum rvn_sprite_err err = read_cgsr(vfs, path, read_limit, &c, &sel,
                                            &hit_read_limit, &raw_bytes);
        add_cold_bytes(cold_bytes, raw_bytes);
        if (hit_read_limit) {
            *cursor = (uint32_t)i;
            return 1;
        }
        if (err == RVN_SPRITE_ERR_OOM) {
            insert_neg_entry(cache, vfs, key, hash, err, SPRITE_NEG_DEFER_FRAME, 0);
            if (reserved) release_miss_reservation(cache, reserved_px, 1);
            continue;
        }
        if (err != RVN_SPRITE_OK) {
            bound_set_fail(b, vfs, path, 0);
            ++(*completed);
            insert_neg_entry(cache, vfs, key, hash, err, SPRITE_NEG_PERM, 0);
            if (reserved) release_miss_reservation(cache, reserved_px, 1);
            continue;
        }

        struct rvn_sprite meta;
        uint64_t needed_bytes;
        err = extract_sprite_dims(&c, &sel, &meta, &needed_bytes);
        if (err != RVN_SPRITE_OK || needed_bytes > SIZE_MAX ||
            needed_bytes > cache->stats.budget_bytes) {
            rvn_cgsr_free(&c);
            bound_set_fail(b, vfs, path, (err == RVN_SPRITE_OK && needed_bytes > 0 &&
                              needed_bytes <= SIZE_MAX) ? (size_t)(needed_bytes - 1u) : 0);
            ++(*completed);
            insert_neg_entry(cache, vfs, key, hash,
                             err != RVN_SPRITE_OK ? err : RVN_SPRITE_ERR_BUDGET,
                             SPRITE_NEG_PERM, 0);
            if (reserved) release_miss_reservation(cache, reserved_px, 1);
            continue;
        }

        if (had_prior_loads) {
            const size_t rem = byte_limit > *cold_bytes ? byte_limit - *cold_bytes : 0;
            if (needed_bytes > rem) {
                rvn_cgsr_free(&c);
                insert_neg_entry(cache, vfs, key, hash, RVN_SPRITE_ERR_BUDGET,
                                 SPRITE_NEG_DEFER_FRAME, 0);
                *cursor = (uint32_t)i;
                return 1;
            }
        }

        struct rvn_sprite_bound resolved;
        bound_set_ok(&resolved, vfs, path, &meta);
        int overlaps = rvn_world_sprite_overlaps_view(view, vw, vh, it->x, it->y, it->z,
                                                      meta.w, meta.h, meta.regx, meta.regy);
        int in_sprite_budget = overlaps && can_claim_slot;
        int room_in_cache;
        if (reserved) {
            room_in_cache = has_room_for_slot(cache) &&
                has_room_for_bytes(cache, (size_t)needed_bytes);
        } else {
            size_t committed_bytes = cache->pinned_bytes + cache->reserved_miss_bytes;
            uint32_t committed_entries = cache->pinned_entries + cache->reserved_miss_entries;
            room_in_cache = committed_entries < RVN_SPRITE_MAX_ENTRIES &&
                committed_bytes <= cache->stats.budget_bytes &&
                needed_bytes <= cache->stats.budget_bytes - committed_bytes;
        }
        if (in_sprite_budget && room_in_cache) {
            ++cache->stats.misses;
            size_t bytes, needed_out = 0;
            uint8_t transient_budget = 0;
            add_cold_bytes(cold_bytes, (size_t)needed_bytes);
            err = decode_parsed_sprite(cache, &c, &sel, &meta, (size_t)needed_bytes,
                                       &sp, &bytes, &transient_budget, &needed_out);
            rvn_cgsr_free(&c);
            if (err == RVN_SPRITE_OK) {
                int inserted = insert_pos_entry(cache, vfs, key, hash, sp, bytes);
                if (inserted) {
                    *b = resolved;
                    *sprite_cutoff = maybe_refresh_sprite_cutoff(cache, vfs, view, vw, vh,
                                                                 items, item_count, sprite_cap,
                                                                 *sprite_cutoff, vis, hash,
                                                                 key, &resolved);
                    ++(*completed);
                } else {
                    free((void *)sp.rgba);
                    free((void *)sp.zbuf);
                }
                if (reserved) release_miss_reservation(cache, reserved_px, !inserted);
                continue;
            }
            if (err == RVN_SPRITE_ERR_BUDGET) {
                insert_neg_entry(cache, vfs, key, hash, err, SPRITE_NEG_BUDGET, needed_out);
                if (reserved) release_miss_reservation(cache, reserved_px, 1);
                continue;
            }
        } else {
            add_cold_bytes(cold_bytes, (size_t)needed_bytes);
            err = validate_cgsr_payload(&c, &sel);
            rvn_cgsr_free(&c);
            if (err == RVN_SPRITE_OK) {
                *b = resolved;
                ++(*completed);
                if (in_sprite_budget)
                    insert_neg_entry(cache, vfs, key, hash, RVN_SPRITE_ERR_BUDGET,
                                     SPRITE_NEG_BUDGET, (size_t)needed_bytes);
                if (reserved) release_miss_reservation(cache, reserved_px, 1);
                continue;
            }
        }

        if (err == RVN_SPRITE_ERR_OOM) {
            insert_neg_entry(cache, vfs, key, hash, err, SPRITE_NEG_DEFER_FRAME, 0);
        } else {
            bound_set_fail(b, vfs, path, 0);
            ++(*completed);
            insert_neg_entry(cache, vfs, key, hash, err, SPRITE_NEG_PERM, 0);
        }
        if (reserved) release_miss_reservation(cache, reserved_px, 1);
    }
    *cursor = (uint32_t)start;
    return 0;
}

static void assemble_emit(struct rvn_sprite_cache *cache, const struct rvn_vfs *vfs,
                          const struct rvn_world_view *view, uint32_t vw, uint32_t vh,
                          const struct rvn_sprite_placement *items, uint32_t item_count,
                          const uint32_t *cand_items, size_t cand_count,
                          int resolve_bounds, struct rvn_world_sprite *sprites,
                          uint32_t sprite_cap, uint32_t *out_sprite_count,
                          struct rvn_world_marker *markers, uint32_t marker_cap,
                          uint32_t *out_marker_count, size_t *out_cutoff)
{
    const struct sprite_view_env env = sprite_view_env_init(view, vw, vh);
    uint32_t sc = 0, mc = 0;
    size_t emit_cutoff = sprite_cap == 0 ? 0 : item_count;
    for (size_t k = 0, count = cand_items ? cand_count : item_count; k < count; ++k) {
        size_t i = cand_items ? cand_items[k] : k;
        const struct rvn_sprite_placement *it = &items[i];
        if (!placement_within_max_envelope(&env, it))
            continue;
        struct rvn_sprite_bound *b = it->bound;
        const char *path = it->imagery;
        if (b && b->state != 0 && !bound_valid_for(b, vfs, path, cache->stats.budget_bytes))
            b->state = 0;
        if (resolve_bounds && b && b->state == 0 && path && *path) {
            struct rvn_sprite sp;
            size_t len = strlen(path);
            if (cache_lookup_resident(cache, vfs, path, 0, 0, &sp)) {
                bound_set_ok(b, vfs, path, &sp);
            } else if (len >= RVN_SPRITE_PATH_MAX) {
                bound_set_fail(b, vfs, path, 0);
            } else {
                char key[RVN_SPRITE_PATH_MAX];
                uint32_t hash = normalize_path(vfs, path, len, key);
                uint32_t id = cache->neg.buckets[find_bucket(&cache->neg, vfs, vfs->mount_count, key, hash)];
                if (id && id != SPRITE_TOMBSTONE &&
                    cache->neg.entries[id].neg_kind == SPRITE_NEG_PERM) {
                    bound_set_fail(b, vfs, path, (cache->neg.entries[id].neg_err == RVN_SPRITE_ERR_BUDGET)
                        ? cache->stats.budget_bytes : 0);
                }
            }
        }
        if (sprite_cap > 0 && b && b->state == 1 && path && *path) {
            uint64_t px = bound_pixel_bytes(b);
            if (px > cache->stats.budget_bytes) {
                bound_set_fail(b, vfs, path, (px > 0 && px <= SIZE_MAX) ? (size_t)(px - 1u) : 0);
            } else {
                /* A validated rect clipped entirely outside the viewport draws zero
                 * pixels even when resident, so suppress its anchor marker too. */
                if (!rvn_world_sprite_overlaps_view(view, vw, vh, it->x, it->y, it->z,
                                                   b->w, b->h, b->regx, b->regy))
                    continue;
                struct rvn_sprite sp;
                if (sc < sprite_cap && cache_lookup_resident(cache, vfs, path, 1, 1, &sp)) {
                    bound_set_ok(b, vfs, path, &sp);
                    sprites[sc++] = (struct rvn_world_sprite){
                        .x = it->x, .y = it->y, .z = it->z,
                        .w = sp.w, .h = sp.h, .regx = sp.regx, .regy = sp.regy,
                        .rgba = sp.rgba, .flags = it->flags,
                        .regz = sp.regz, .zbuf = sp.zbuf
                    };
                    if (sc == sprite_cap)
                        emit_cutoff = i;
                    continue;
                }
            }
        }
        if (mc < marker_cap && rvn_world_marker_overlaps_view(view, vw, vh, it->x, it->y, it->z)) {
            markers[mc++] = (struct rvn_world_marker){
                .x = it->x, .y = it->y, .z = it->z, .class_id = it->class_id
            };
        }
    }
    *out_sprite_count = sc;
    *out_marker_count = mc;
    if (out_cutoff != NULL)
        *out_cutoff = emit_cutoff;
}

static size_t pin_visible_prefix(struct rvn_sprite_cache *cache,
                                 const struct rvn_vfs *vfs,
                                 const struct rvn_world_view *view,
                                 uint32_t vw, uint32_t vh,
                                 const struct rvn_sprite_placement *items,
                                 uint32_t item_count, uint32_t sprite_cap,
                                 struct assemble_vis *vis, int track_misses,
                                 size_t *out_cand_count)
{
    const struct sprite_view_env env = sprite_view_env_init(view, vw, vh);
    if (sprite_cap == 0)
        return 0;
    int cand_ok = 1;
    if (out_cand_count)
        *out_cand_count = 0;
    reserve_reset(cache);
    uint32_t drawn = 0, reserved_draws = 0;
    uint32_t reserved_entries = cache->get_pinned_entries;
    size_t reserved_bytes = cache->get_pinned_bytes;
    for (size_t i = 0; i < item_count; ++i) {
        const struct rvn_sprite_placement *it = &items[i];
        if (!placement_within_max_envelope(&env, it))
            continue;
        if (out_cand_count)
            cand_ok = cand_ok && cand_push(cache, out_cand_count, (uint32_t)i);
        struct rvn_sprite_bound *b = it->bound;
        const char *path = it->imagery;
        if (b && b->state != 0 && !bound_valid_for(b, vfs, path, cache->stats.budget_bytes))
            b->state = 0;
        if (cache->pos.head != 0 && b && b->state == 0 && path && *path) {
            struct rvn_sprite sp;
            if (cache_lookup_resident(cache, vfs, path, 0, 0, &sp) &&
                rvn_world_sprite_overlaps_view(view, vw, vh, it->x, it->y,
                                               it->z, sp.w, sp.h, sp.regx,
                                               sp.regy)) {
                bound_set_ok(b, vfs, path, &sp);
            }
        }
        if (vis && b && b->state == 0 && path && *path &&
            strlen(path) < RVN_SPRITE_PATH_MAX &&
            (rvn_world_marker_overlaps_view(view, vw, vh, it->x, it->y, it->z) ||
             placement_overlaps_envelope(view, vw, vh, it)))
            vis_record(cache, vis, (uint32_t)i);
        if (!b || b->state != 1 || !path || !*path)
            continue;
        uint64_t px_bytes = bound_pixel_bytes(b);
        if (px_bytes > cache->stats.budget_bytes ||
            !rvn_world_sprite_overlaps_view(view, vw, vh, it->x, it->y, it->z,
                                            b->w, b->h, b->regx, b->regy))
            continue;
        size_t len = strlen(path);
        if (len >= RVN_SPRITE_PATH_MAX)
            continue;
        if (vis)
            vis_record(cache, vis, (uint32_t)i);
        char key[RVN_SPRITE_PATH_MAX];
        uint32_t hash = normalize_path(vfs, path, len, key);
        uint32_t pos_id = cache->pos.head != 0 ? cache->pos.buckets[find_bucket(&cache->pos, vfs, vfs->mount_count, key, hash)] : 0;
        if (pos_id && pos_id != SPRITE_TOMBSTONE) {
            struct sprite_entry *e = &cache->pos.entries[pos_id];
            int found = 0;
            uint32_t slot = reserve_find_slot(cache, vfs, items, key, hash, &found);
            if (found) {
                if (reserved_draws < sprite_cap)
                    ++reserved_draws;
            } else {
                const int already_get = e->get_epoch == cache->frame_epoch;
                const uint32_t add_entries = already_get ? 0u : 1u;
                const size_t add_bytes = already_get ? 0u : e->bytes;
                if (reserved_draws < sprite_cap &&
                    reserved_entries <= RVN_SPRITE_MAX_ENTRIES &&
                    add_entries <= RVN_SPRITE_MAX_ENTRIES - reserved_entries &&
                    reserved_bytes <= cache->stats.budget_bytes &&
                    add_bytes <= cache->stats.budget_bytes - reserved_bytes) {
                    cache->reserve_bucket_epoch[slot] = cache->reserve_epoch;
                    cache->reserve_bucket_item[slot] = (uint32_t)i;
                    cache->reserve_bucket_miss_idx[slot] = 0u;
                    cache->reserve_bucket_hash[slot] = hash;
                    reserved_entries += add_entries;
                    reserved_bytes += add_bytes;
                    ++reserved_draws;
                    unlink_entry(&cache->pos, pos_id);
                    push_mru(&cache->pos, pos_id);
                    pin_pos_entry(cache, e);
                }
            }
            if (++drawn == sprite_cap) {
                if (vis)
                    vis->drawn_bound = drawn;
                if (out_cand_count && cand_ok) {
                    for (size_t j = i + 1; j < item_count; ++j) {
                        if (placement_within_max_envelope(&env, &items[j]))
                            cand_ok = cand_ok && cand_push(cache, out_cand_count, (uint32_t)j);
                    }
                }
                if (out_cand_count && !cand_ok)
                    *out_cand_count = SIZE_MAX;
                return i;
            }
            continue;
        }

        if (reserved_draws >= sprite_cap)
            continue;
        uint32_t neg_id = cache->neg.buckets[find_bucket(&cache->neg, vfs, vfs->mount_count, key, hash)];
        if (neg_id && neg_id != SPRITE_TOMBSTONE) {
            const struct sprite_entry *neg = &cache->neg.entries[neg_id];
            if (neg->neg_kind == SPRITE_NEG_PERM ||
                (neg->neg_kind == SPRITE_NEG_DEFER_FRAME && neg->pinned_epoch == cache->frame_epoch))
                continue;
        }
        int found = 0;
        uint32_t slot = reserve_find_slot(cache, vfs, items, key, hash, &found);
        if (found) {
            ++reserved_draws;
        } else if (reserved_entries < RVN_SPRITE_MAX_ENTRIES &&
                   reserved_bytes <= cache->stats.budget_bytes &&
                   (size_t)px_bytes <= cache->stats.budget_bytes - reserved_bytes) {
            cache->reserve_bucket_epoch[slot] = cache->reserve_epoch;
            cache->reserve_bucket_item[slot] = (uint32_t)i;
            cache->reserve_bucket_miss_idx[slot] = track_misses
                ? record_reserve_miss(cache, vfs, key, (size_t)px_bytes) : 0u;
            cache->reserve_bucket_hash[slot] = hash;
            ++reserved_entries;
            reserved_bytes += (size_t)px_bytes;
            cache->reserved_miss_bytes += (size_t)px_bytes;
            ++cache->reserved_miss_entries;
            ++reserved_draws;
        }
    }
    if (vis)
        vis->drawn_bound = drawn;
    if (out_cand_count && !cand_ok)
        *out_cand_count = SIZE_MAX;
    return item_count;
}

static int repin_frame_impl(struct rvn_sprite_cache *cache,
                            const struct rvn_vfs *vfs,
                            const struct rvn_world_view *view,
                            uint32_t vw, uint32_t vh,
                            const struct rvn_sprite_placement *items,
                            uint32_t item_count, uint32_t sprite_cap,
                            int advance_frame)
{
    if (!cache || !vfs || !view || vw == 0 || vh == 0 ||
        vw > RVN_SCENE_MAX_DIM || vh > RVN_SCENE_MAX_DIM ||
        view->zoom_shift < 0 || view->zoom_shift > 8 ||
        sprite_cap > RVN_SCENE_MAX_WORLD_SPRITES ||
        (item_count > 0 && !items))
        return -1;

    if (advance_frame)
        rvn_sprite_cache_begin_frame(cache);
    else
        unpin_pos_all(cache);
    reserve_reset(cache);
    if (item_count > 0)
        (void)pin_visible_prefix(cache, vfs, view, vw, vh, items, item_count,
                                 sprite_cap, NULL, advance_frame, NULL);
    cache->prepare_active = (advance_frame && item_count > 0 && !cache->reserve_oom) ? 1u : 0u;
    return 0;
}

int rvn_sprite_cache_prepare_frame(struct rvn_sprite_cache *cache,
                                  const struct rvn_vfs *vfs,
                                  const struct rvn_world_view *view,
                                  uint32_t vw, uint32_t vh,
                                  const struct rvn_sprite_placement *items,
                                  uint32_t item_count, uint32_t sprite_cap)
{
    return repin_frame_impl(cache, vfs, view, vw, vh, items, item_count,
                            sprite_cap, 1);
}

int rvn_sprite_cache_repin_frame(struct rvn_sprite_cache *cache,
                                const struct rvn_vfs *vfs,
                                const struct rvn_world_view *view,
                                uint32_t vw, uint32_t vh,
                                const struct rvn_sprite_placement *items,
                                uint32_t item_count, uint32_t sprite_cap)
{
    return repin_frame_impl(cache, vfs, view, vw, vh, items, item_count,
                            sprite_cap, 0);
}

int rvn_sprite_assemble_frame(struct rvn_sprite_cache *cache,
                              const struct rvn_vfs *vfs,
                              const struct rvn_world_view *view,
                              uint32_t vw, uint32_t vh,
                              const struct rvn_sprite_placement *items,
                              uint32_t item_count,
                              struct rvn_world_sprite *sprites,
                              uint32_t sprite_cap,
                              uint32_t *out_sprite_count,
                              struct rvn_world_marker *markers,
                              uint32_t marker_cap,
                              uint32_t *out_marker_count)
{
    if (!cache || !vfs || !view || vw == 0 || vh == 0 ||
        vw > RVN_SCENE_MAX_DIM || vh > RVN_SCENE_MAX_DIM ||
        view->zoom_shift < 0 || view->zoom_shift > 8 ||
        !out_sprite_count || !out_marker_count ||
        sprite_cap > RVN_SCENE_MAX_WORLD_SPRITES ||
        marker_cap > RVN_SCENE_MAX_WORLD_MARKERS ||
        (item_count > 0 && !items) || (sprite_cap > 0 && !sprites) ||
        (marker_cap > 0 && !markers))
        return -1;

    *out_sprite_count = 0;
    *out_marker_count = 0;
    rvn_sprite_cache_begin_frame(cache);

    if (item_count == 0)
        return 0;

    struct assemble_vis vis = {0};
    size_t cand_count = 0;
    size_t sprite_cutoff = pin_visible_prefix(cache, vfs, view, vw, vh, items,
                                              item_count, sprite_cap, &vis, 0,
                                              sprite_cap ? &cand_count : NULL);
    uint32_t empty_candidate = 0;
    const uint32_t *cand_items = sprite_cap && cand_count != SIZE_MAX
        ? (cache->cand_items ? cache->cand_items : &empty_candidate) : NULL;
    if (vis.vis_count >= sprite_cap && !vis.overflow) {
        for (size_t k = 0; k < vis.vis_count; ++k) {
            const char *path = items[cache->vis_items[k]].imagery;
            char key[RVN_SPRITE_PATH_MAX];
            uint32_t hash = normalize_path(vfs, path, strlen(path), key);
            ++vis.bucket_counts[hash & (SPRITE_VIS_BUCKETS - 1u)];
        }
        vis.buckets_ready = 1;
    }

    const uint32_t vis_reserve = RVN_SPRITE_MAX_FRAME_LOADS - RVN_SPRITE_MAX_FRAME_LOADS / 4u;
    const uint32_t near_reserve = RVN_SPRITE_MAX_FRAME_LOADS - vis_reserve;
    const size_t vis_byte_reserve = RVN_SPRITE_MAX_FRAME_BYTES - RVN_SPRITE_MAX_FRAME_BYTES / 4u;
    const size_t near_byte_reserve = RVN_SPRITE_MAX_FRAME_BYTES - vis_byte_reserve;
    uint32_t cold_loads = 0;
    uint32_t completed = 0;
    size_t cold_bytes = 0;

    int first_vis = cache->assemble_near_first ? 0 : 1;
    uint32_t first_load_limit = first_vis ? vis_reserve : near_reserve;
    size_t first_byte_limit = first_vis ? vis_byte_reserve : near_byte_reserve;
    cache->assemble_near_first = 0;

    int first_paused = assemble_probe_pass(cache, vfs, view, vw, vh, items, item_count,
                                           sprite_cap, cand_items, cand_count, &sprite_cutoff, &vis, first_vis, !first_vis,
                                           first_vis ? &cache->assemble_cursor[0] : &cache->assemble_near_cursor,
                                           &cold_loads, first_load_limit,
                                           &cold_bytes, first_byte_limit, &completed);
    if (!first_vis)
        first_paused |= assemble_probe_pass(cache, vfs, view, vw, vh, items, item_count,
                                            sprite_cap, cand_items, cand_count, &sprite_cutoff, &vis, 0, 0,
                                            &cache->assemble_cursor[1],
                                            &cold_loads, first_load_limit,
                                            &cold_bytes, first_byte_limit, &completed);
    uint32_t before_second = completed;
    int second_paused = assemble_probe_pass(cache, vfs, view, vw, vh, items, item_count,
                                            sprite_cap, cand_items, cand_count, &sprite_cutoff, &vis, !first_vis, first_vis,
                                            first_vis ? &cache->assemble_near_cursor : &cache->assemble_cursor[0],
                                            &cold_loads, RVN_SPRITE_MAX_FRAME_LOADS,
                                            &cold_bytes, RVN_SPRITE_MAX_FRAME_BYTES,
                                            &completed);
    if (first_vis)
        second_paused |= assemble_probe_pass(cache, vfs, view, vw, vh, items, item_count,
                                             sprite_cap, cand_items, cand_count, &sprite_cutoff, &vis, 0, 0,
                                             &cache->assemble_cursor[1],
                                             &cold_loads, RVN_SPRITE_MAX_FRAME_LOADS,
                                             &cold_bytes, RVN_SPRITE_MAX_FRAME_BYTES,
                                             &completed);
    if (first_vis && second_paused && completed == before_second)
        cache->assemble_near_first = 1;
    if ((first_paused || cache->reserve_failed) && !probe_budget_exhausted(cold_loads, RVN_SPRITE_MAX_FRAME_LOADS,
                                                cold_bytes, RVN_SPRITE_MAX_FRAME_BYTES)) {
        (void)assemble_probe_pass(cache, vfs, view, vw, vh, items, item_count,
                                  sprite_cap, cand_items, cand_count, &sprite_cutoff, &vis, first_vis, !first_vis,
                                  first_vis ? &cache->assemble_cursor[0] : &cache->assemble_near_cursor,
                                  &cold_loads, RVN_SPRITE_MAX_FRAME_LOADS,
                                  &cold_bytes, RVN_SPRITE_MAX_FRAME_BYTES,
                                  &completed);
        if (!first_vis)
            (void)assemble_probe_pass(cache, vfs, view, vw, vh, items, item_count,
                                      sprite_cap, cand_items, cand_count, &sprite_cutoff, &vis, 0, 0,
                                      &cache->assemble_cursor[1],
                                      &cold_loads, RVN_SPRITE_MAX_FRAME_LOADS,
                                      &cold_bytes, RVN_SPRITE_MAX_FRAME_BYTES,
                                      &completed);
    }

    assemble_emit(cache, vfs, view, vw, vh, items, item_count, cand_items, cand_count, 0,
                  sprites, sprite_cap, out_sprite_count, markers, marker_cap, out_marker_count,
                  NULL);
    return 0;
}

void rvn_sprite_decode_vfs(const struct rvn_vfs *vfs, const char *path,
                           size_t budget_bytes, int decode_pixels,
                           struct rvn_sprite_decoded *out)
{
    if (!out)
        return;
    *out = (struct rvn_sprite_decoded){0};
    if (!vfs || !path || !*path || !budget_bytes || strlen(path) >= RVN_SPRITE_PATH_MAX) {
        out->err = RVN_SPRITE_ERR_ARG;
        return;
    }
    out->vfs = vfs;
    out->vfs_mounts = vfs->mount_count;
    out->budget_bytes = budget_bytes;
    for (size_t i = 0; path[i] != '\0'; ++i)
        out->path[i] = (char)fold_vfs_ch((unsigned char)path[i]);

    struct rvn_cgsr c;
    struct sprite_selection sel;
    enum rvn_sprite_err err = read_cgsr(vfs, path, RVN_CGSR_MAX_BYTES, &c, &sel, NULL, NULL);
    if (err == RVN_SPRITE_ERR_OOM) {
        out->err = err;
        out->transient = 1;
        return;
    }
    if (err != RVN_SPRITE_OK) {
        out->err = err;
        return;
    }

    struct rvn_sprite meta;
    uint64_t needed_bytes;
    err = extract_sprite_dims(&c, &sel, &meta, &needed_bytes);
    if (err != RVN_SPRITE_OK || needed_bytes > SIZE_MAX || needed_bytes > budget_bytes) {
        rvn_cgsr_free(&c);
        if (err == RVN_SPRITE_OK && needed_bytes > SIZE_MAX) out->budget_bytes = SIZE_MAX;
        out->err = err != RVN_SPRITE_OK ? err : RVN_SPRITE_ERR_BUDGET;
        return;
    }

    if (decode_pixels) {
        const size_t pixels = (size_t)meta.w * meta.h;
        const size_t rgba_bytes = pixels * 4u;
        uint8_t *rgba = malloc(rgba_bytes);
        if (!rgba) {
            rvn_cgsr_free(&c);
            out->err = RVN_SPRITE_ERR_OOM;
            out->transient = 1;
            return;
        }
        enum rvn_cgsr_err d_err = decode_cgsr_payload(&c, &sel, rgba, rgba_bytes);
        uint16_t *zbuf = NULL;
        if (d_err == RVN_CGSR_OK && meta.has_zbuf) {
            zbuf = malloc(pixels * sizeof(uint16_t));
            if (!zbuf) {
                d_err = RVN_CGSR_ERR_OOM;
            } else {
                enum rvn_cgsr_err z_err = rvn_cgsr_decode_zbuf_into(&c, sel.bitmap_idx,
                                                                    zbuf, pixels);
                if (z_err != RVN_CGSR_OK) {
                    free(zbuf);
                    zbuf = NULL;
                    if (z_err == RVN_CGSR_ERR_OOM)
                        d_err = z_err;
                }
            }
        }
        rvn_cgsr_free(&c);
        if (d_err == RVN_CGSR_OK) {
            out->sprite = meta;
            out->sprite.rgba = rgba;
            out->sprite.zbuf = zbuf;
            out->sprite.has_zbuf = zbuf != NULL;
            out->bytes = rgba_bytes + (zbuf ? pixels * 2u : 0u);
            out->want_pixels = 1;
            out->err = RVN_SPRITE_OK;
            return;
        }
        free(rgba);
        if (d_err == RVN_CGSR_ERR_OOM) {
            out->err = RVN_SPRITE_ERR_OOM;
            out->transient = 1;
        } else if (d_err == RVN_CGSR_ERR_UNSUPPORTED) {
            out->err = RVN_SPRITE_ERR_UNSUPPORTED;
        } else {
            out->err = RVN_SPRITE_ERR_FORMAT;
        }
        return;
    }

    enum rvn_sprite_err v_err = validate_cgsr_payload(&c, &sel);
    rvn_cgsr_free(&c);
    if (v_err == RVN_SPRITE_OK) {
        out->sprite = meta;
        out->bytes = (size_t)needed_bytes;
    }
    out->err = v_err;
    out->transient = v_err == RVN_SPRITE_ERR_OOM;
}

void rvn_sprite_decoded_free(struct rvn_sprite_decoded *d)
{
    if (!d)
        return;
    free((void *)d->sprite.rgba);
    d->sprite.rgba = NULL;
    free((void *)d->sprite.zbuf);
    d->sprite.zbuf = NULL;
    d->bytes = 0;
}

int rvn_sprite_cache_adopt(struct rvn_sprite_cache *cache, const struct rvn_vfs *vfs,
                           const char *path, struct rvn_sprite_bound *bound,
                           struct rvn_sprite_decoded *d)
{
    if (!cache || !vfs || !path || !*path || !d) {
        rvn_sprite_decoded_free(d);
        return -1;
    }
    size_t expected_bytes = 0;
    if (d->err == RVN_SPRITE_OK) {
        if (d->sprite.w < 1 || d->sprite.w > RVN_CGSR_MAX_DIM ||
            d->sprite.h < 1 || d->sprite.h > RVN_CGSR_MAX_DIM ||
            d->sprite.regx < -RVN_SPRITE_MAX_REG || d->sprite.regx > RVN_SPRITE_MAX_REG ||
            d->sprite.regy < -RVN_SPRITE_MAX_REG || d->sprite.regy > RVN_SPRITE_MAX_REG) {
            rvn_sprite_decoded_free(d);
            return -1;
        }
        uint64_t need = (uint64_t)d->sprite.w * (uint64_t)d->sprite.h *
            (d->sprite.has_zbuf ? 6u : 4u);
        if (need > SIZE_MAX) {
            rvn_sprite_decoded_free(d);
            return -1;
        }
        expected_bytes = (size_t)need;
        if (d->bytes != expected_bytes && (d->sprite.rgba || d->bytes != 0)) {
            rvn_sprite_decoded_free(d);
            return -1;
        }
    }
    if (d->path[0] == '\0' || !memchr(d->path, '\0', sizeof d->path) ||
        !path_matches_norm(path, d->path)) {
        rvn_sprite_decoded_free(d);
        return -1;
    }
    if (d->vfs != vfs || d->vfs_mounts != vfs->mount_count) {
        rvn_sprite_decoded_free(d);
        if (bound && !bound_valid_for(bound, vfs, path, cache->stats.budget_bytes))
            bound->state = 0;
        return 0;
    }
    if (d->err == RVN_SPRITE_ERR_BUDGET && !d->transient &&
        d->budget_bytes < cache->stats.budget_bytes) {
        rvn_sprite_decoded_free(d);
        return 0;
    }
    size_t len = strlen(path);
    if (len >= RVN_SPRITE_PATH_MAX) {
        rvn_sprite_decoded_free(d);
        if (bound) {
            bound_set_fail(bound, vfs, path, 0);
        }
        return 0;
    }

    char key[RVN_SPRITE_PATH_MAX];
    uint32_t hash = normalize_path(vfs, path, len, key);
    uint32_t neg_id = cache->neg.buckets[find_bucket(&cache->neg, vfs, vfs->mount_count, key, hash)];
    if (neg_id && neg_id != SPRITE_TOMBSTONE)
        remove_neg_entry(cache, neg_id);

    uint32_t pos_id = cache->pos.buckets[find_bucket(&cache->pos, vfs, vfs->mount_count, key, hash)];
    if (pos_id && pos_id != SPRITE_TOMBSTONE) {
        const struct rvn_sprite *cur = &cache->pos.entries[pos_id].sprite;
        (void)consume_reserve_miss(cache, vfs, key, hash, 0);
        rvn_sprite_decoded_free(d);
        if (bound) {
            bound_set_ok(bound, vfs, path, cur);
        }
        return 0;
    }

    if (d->err == RVN_SPRITE_OK && expected_bytes <= cache->stats.budget_bytes) {
        if (bound) {
            bound_set_ok(bound, vfs, path, &d->sprite);
        }
        if (!d->sprite.rgba)
            return 0;
    }

    if (d->err == RVN_SPRITE_OK) {
        if (expected_bytes > cache->stats.budget_bytes) {
            (void)consume_reserve_miss(cache, vfs, key, hash, 1);
            rvn_sprite_decoded_free(d);
            if (bound) {
                bound_set_fail(bound, vfs, path, expected_bytes > 0 ? expected_bytes - 1u : cache->stats.budget_bytes);
            }
            insert_neg_entry(cache, vfs, key, hash, RVN_SPRITE_ERR_BUDGET,
                             SPRITE_NEG_PERM, expected_bytes);
            return 0;
        }

        int fits_committed = 1;
        int may_insert = 1;
        if (cache->prepare_active) {
            const int was_reserved = consume_reserve_miss(cache, vfs, key, hash, 0);
            const size_t committed_bytes = cache->pinned_bytes + cache->reserved_miss_bytes;
            const uint32_t committed_entries = cache->pinned_entries + cache->reserved_miss_entries;
            fits_committed = committed_entries < RVN_SPRITE_MAX_ENTRIES &&
                committed_bytes <= cache->stats.budget_bytes &&
                expected_bytes <= cache->stats.budget_bytes - committed_bytes;
            const int fits_no_evict = cache->pos.free_head != 0 &&
                expected_bytes <= cache->stats.budget_bytes - cache->stats.used_bytes;
            may_insert = fits_committed && (was_reserved || fits_no_evict);
        }
        if (may_insert && has_room_for_slot(cache) &&
            has_room_for_bytes(cache, expected_bytes) &&
            insert_pos_entry(cache, vfs, key, hash, d->sprite, expected_bytes)) {
            ++cache->stats.misses;
            d->sprite.rgba = NULL;
            d->sprite.zbuf = NULL;
            d->bytes = 0;
            return 0;
        }

        rvn_sprite_decoded_free(d);
        if (!cache->prepare_active || !fits_committed)
            insert_neg_entry(cache, vfs, key, hash, RVN_SPRITE_ERR_BUDGET,
                             SPRITE_NEG_BUDGET, expected_bytes);
        return 0;
    }

    enum rvn_sprite_err err = d->err;
    (void)consume_reserve_miss(cache, vfs, key, hash, 1);
    rvn_sprite_decoded_free(d);
    if (!d->transient && bound) {
        bound_set_fail(bound, vfs, path, (err == RVN_SPRITE_ERR_BUDGET && d->budget_bytes < SIZE_MAX) ? d->budget_bytes : 0);
    }
    insert_neg_entry(cache, vfs, key, hash, err,
                     d->transient ? SPRITE_NEG_DEFER_FRAME : SPRITE_NEG_PERM, 0);
    return 0;
}

static void plan_prefetch_reservations(struct rvn_sprite_cache *cache,
                                       const struct rvn_vfs *vfs,
                                       const struct rvn_world_view *view,
                                       uint32_t vw, uint32_t vh,
                                       const struct rvn_sprite_placement *items,
                                       uint32_t sprite_cap, size_t emit_cutoff)
{
    const struct sprite_view_env env = sprite_view_env_init(view, vw, vh);
    reserve_reset(cache);
    if (sprite_cap == 0 || emit_cutoff == 0)
        return;

    uint32_t reserved_draws = 0;
    uint32_t reserved_entries = cache->get_pinned_entries;
    size_t reserved_bytes = cache->get_pinned_bytes;
    for (size_t i = 0; i < emit_cutoff && reserved_draws < sprite_cap; ++i) {
        const struct rvn_sprite_placement *it = &items[i];
        if (!placement_within_max_envelope(&env, it))
            continue;
        struct rvn_sprite_bound *b = it->bound;
        const char *path = it->imagery;
        if (b && b->state != 0 && !bound_valid_for(b, vfs, path, cache->stats.budget_bytes))
            b->state = 0;
        if (!b || b->state != 1 || !path || !*path)
            continue;
        uint64_t px_bytes = bound_pixel_bytes(b);
        if (px_bytes > cache->stats.budget_bytes ||
            !rvn_world_sprite_overlaps_view(view, vw, vh, it->x, it->y, it->z,
                                            b->w, b->h, b->regx, b->regy))
            continue;
        size_t len = strlen(path);
        if (len >= RVN_SPRITE_PATH_MAX)
            continue;
        char key[RVN_SPRITE_PATH_MAX];
        uint32_t hash = normalize_path(vfs, path, len, key);
        uint32_t pos_id = cache->pos.buckets[find_bucket(&cache->pos, vfs, vfs->mount_count, key, hash)];
        uint32_t add_entries = 1;
        size_t add_bytes = (size_t)px_bytes;
        if (pos_id && pos_id != SPRITE_TOMBSTONE) {
            const struct sprite_entry *e = &cache->pos.entries[pos_id];
            const int already_get = e->get_epoch == cache->frame_epoch;
            add_entries = already_get ? 0u : 1u;
            add_bytes = already_get ? 0u : e->bytes;
        } else {
            uint32_t neg_id = cache->neg.buckets[find_bucket(&cache->neg, vfs, vfs->mount_count, key, hash)];
            const struct sprite_entry *neg = neg_id && neg_id != SPRITE_TOMBSTONE
                ? &cache->neg.entries[neg_id] : NULL;
            if (neg && neg->neg_kind == SPRITE_NEG_PERM) {
                bound_set_fail(b, vfs, path, (neg->neg_err == RVN_SPRITE_ERR_BUDGET)
                    ? cache->stats.budget_bytes : 0);
                continue;
            }
            if (neg && neg->neg_kind == SPRITE_NEG_DEFER_FRAME &&
                neg->pinned_epoch == cache->frame_epoch)
                continue;
        }
        int found = 0;
        uint32_t slot = reserve_find_slot(cache, vfs, items, key, hash, &found);
        if (found) {
            ++reserved_draws;
        } else if (reserved_entries <= RVN_SPRITE_MAX_ENTRIES &&
                   add_entries <= RVN_SPRITE_MAX_ENTRIES - reserved_entries &&
                   reserved_bytes <= cache->stats.budget_bytes &&
                   add_bytes <= cache->stats.budget_bytes - reserved_bytes) {
            cache->reserve_bucket_epoch[slot] = cache->reserve_epoch;
            cache->reserve_bucket_item[slot] = (uint32_t)i;
            cache->reserve_bucket_hash[slot] = hash;
            reserved_entries += add_entries;
            reserved_bytes += add_bytes;
            ++reserved_draws;
        }
    }
}

static int assemble_prefetch_pass(struct rvn_sprite_cache *cache,
                                  const struct rvn_vfs *vfs,
                                  const struct rvn_world_view *view,
                                  uint32_t vw, uint32_t vh,
                                  const struct rvn_sprite_placement *items,
                                  uint32_t item_count, size_t emit_cutoff,
                                  int want_marker_vis, int near_only, uint32_t *cursor,
                                  struct rvn_sprite_prefetch_req *reqs,
                                  uint32_t limit, uint32_t *count)
{
    const struct sprite_view_env env = sprite_view_env_init(view, vw, vh);
    size_t start = *cursor % item_count;
    for (size_t step = 0; step < item_count; ++step) {
        size_t i = (start + step) % item_count;
        const struct rvn_sprite_placement *it = &items[i];
        if (!placement_within_max_envelope(&env, it))
            continue;
        struct rvn_sprite_bound *b = it->bound;
        const char *path = it->imagery;
        if (b && b->state != 0 && !bound_valid_for(b, vfs, path, cache->stats.budget_bytes))
            b->state = 0;
        if (!b || (b->state != 0 && b->state != 1) || !path || !*path)
            continue;
        int marker_vis = rvn_world_marker_overlaps_view(view, vw, vh, it->x, it->y, it->z);
        if (marker_vis != want_marker_vis)
            continue;

        if (!want_marker_vis && near_only && !placement_overlaps_near_band(view, vw, vh, it))
            continue;
        const int can_request_pixels = i < emit_cutoff;
        if (b->state == 1) {
            const uint64_t px_bytes = bound_pixel_bytes(b);
            if (px_bytes > cache->stats.budget_bytes) {
                bound_set_fail(b, vfs, path, (px_bytes > 0 && px_bytes <= SIZE_MAX)
                    ? (size_t)(px_bytes - 1u) : 0);
                continue;
            }
            if (!can_request_pixels ||
                !rvn_world_sprite_overlaps_view(view, vw, vh, it->x, it->y, it->z,
                                               b->w, b->h, b->regx, b->regy))
                continue;
        } else if (!marker_vis && !placement_overlaps_envelope(view, vw, vh, it)) {
            continue;
        }

        size_t len = strlen(path);
        if (len >= RVN_SPRITE_PATH_MAX)
            continue;
        char key[RVN_SPRITE_PATH_MAX];
        uint32_t hash = normalize_path(vfs, path, len, key);
        uint32_t id = cache->neg.buckets[find_bucket(&cache->neg, vfs, vfs->mount_count, key, hash)];
        const struct sprite_entry *neg = id && id != SPRITE_TOMBSTONE
            ? &cache->neg.entries[id] : NULL;
        const struct rvn_sprite_bound *req_bound = b;
        if (b->state == 1) {
            id = cache->pos.buckets[find_bucket(&cache->pos, vfs, vfs->mount_count, key, hash)];
            if (id && id != SPRITE_TOMBSTONE)
                continue;
            if (neg && neg->neg_kind == SPRITE_NEG_PERM) {
                bound_set_fail(b, vfs, path, (neg->neg_err == RVN_SPRITE_ERR_BUDGET)
                    ? cache->stats.budget_bytes : 0);
                continue;
            }
            if (neg && neg->neg_kind == SPRITE_NEG_DEFER_FRAME &&
                neg->pinned_epoch == cache->frame_epoch)
                continue;
            int reserved = 0;
            uint32_t rslot = reserve_find_slot(cache, vfs, items, key, hash, &reserved);
            if (!reserved)
                continue;
            req_bound = items[cache->reserve_bucket_item[rslot]].bound;
        } else if (neg && (neg->neg_kind == SPRITE_NEG_PERM ||
                           (neg->neg_kind == SPRITE_NEG_DEFER_FRAME &&
                            neg->pinned_epoch == cache->frame_epoch))) {
            continue;
        }

        const uint8_t item_want_pixels = (b->state == 1 && can_request_pixels) ? 1u : 0u;
        const struct rvn_sprite_bound *src_b = req_bound ? req_bound : b;
        const size_t item_bytes = item_want_pixels
            ? (size_t)bound_pixel_bytes(src_b) : 0u;
        uint32_t j = 0;
        for (; j < *count; ++j) {
            char req_key[RVN_SPRITE_PATH_MAX];
            normalize_path(vfs, reqs[j].path, strlen(reqs[j].path), req_key);
            if (strcmp(req_key, key) == 0) {
                if (!reqs[j].want_pixels && item_want_pixels) {
                    reqs[j].want_pixels = item_want_pixels;
                    reqs[j].pixel_bytes = item_bytes;
                }
                break;
            }
        }
        if (j < *count)
            continue;
        if (*count >= limit) {
            *cursor = (uint32_t)i;
            return 1;
        }
        reqs[(*count)++] = (struct rvn_sprite_prefetch_req){
            .path = path, .bound = b, .want_pixels = item_want_pixels, .pixel_bytes = item_bytes
        };
    }
    *cursor = (uint32_t)start;
    return 0;
}

int rvn_sprite_assemble_resident(struct rvn_sprite_cache *cache,
                                 const struct rvn_vfs *vfs,
                                 const struct rvn_world_view *view,
                                 uint32_t vw, uint32_t vh,
                                 const struct rvn_sprite_placement *items,
                                 uint32_t item_count,
                                 struct rvn_world_sprite *sprites,
                                 uint32_t sprite_cap,
                                 uint32_t *out_sprite_count,
                                 struct rvn_world_marker *markers,
                                 uint32_t marker_cap,
                                 uint32_t *out_marker_count,
                                 struct rvn_sprite_prefetch_req *reqs,
                                 uint32_t req_cap,
                                 uint32_t *out_req_count)
{
    if (!cache || !vfs || !view || vw == 0 || vh == 0 ||
        vw > RVN_SCENE_MAX_DIM || vh > RVN_SCENE_MAX_DIM ||
        view->zoom_shift < 0 || view->zoom_shift > 8 ||
        !out_sprite_count || !out_marker_count ||
        sprite_cap > RVN_SCENE_MAX_WORLD_SPRITES ||
        marker_cap > RVN_SCENE_MAX_WORLD_MARKERS ||
        (item_count > 0 && !items) || (sprite_cap > 0 && !sprites) ||
        (marker_cap > 0 && !markers) ||
        (req_cap > 0 && (!reqs || !out_req_count)))
        return -1;

    *out_sprite_count = 0;
    *out_marker_count = 0;
    if (out_req_count)
        *out_req_count = 0;
    if (item_count == 0)
        return 0;

    size_t emit_cutoff = 0;
    assemble_emit(cache, vfs, view, vw, vh, items, item_count, NULL, 0, 1,
                  sprites, sprite_cap, out_sprite_count, markers, marker_cap, out_marker_count,
                  &emit_cutoff);
    if (!reqs || req_cap == 0)
        return 0;

    plan_prefetch_reservations(cache, vfs, view, vw, vh, items, sprite_cap, emit_cutoff);
    const uint32_t near_reserve = req_cap / 4u;
    const int first_vis = !cache->assemble_near_first;
    /* Give the near pass one request when it goes first and the quota rounds to zero. */
    const uint32_t first_limit = first_vis ? req_cap - near_reserve
        : (near_reserve ? near_reserve : 1u);
    uint32_t rc = 0;

    int first_paused = assemble_prefetch_pass(cache, vfs, view, vw, vh, items, item_count,
                                              emit_cutoff, first_vis, !first_vis,
                                              first_vis ? &cache->prefetch_cursor[0] : &cache->prefetch_near_cursor,
                                              reqs, first_limit, &rc);
    if (!first_vis)
        first_paused |= assemble_prefetch_pass(cache, vfs, view, vw, vh, items, item_count,
                                               emit_cutoff, 0, 0, &cache->prefetch_cursor[1],
                                               reqs, first_limit, &rc);
    uint32_t before_second = rc;
    int second_paused = assemble_prefetch_pass(cache, vfs, view, vw, vh, items, item_count,
                                               emit_cutoff, !first_vis, first_vis,
                                               first_vis ? &cache->prefetch_near_cursor : &cache->prefetch_cursor[0],
                                               reqs, req_cap, &rc);
    if (first_vis)
        second_paused |= assemble_prefetch_pass(cache, vfs, view, vw, vh, items, item_count,
                                                emit_cutoff, 0, 0, &cache->prefetch_cursor[1],
                                                reqs, req_cap, &rc);
    cache->assemble_near_first = first_vis && second_paused && rc == before_second;
    if (first_paused && rc < req_cap) {
        (void)assemble_prefetch_pass(cache, vfs, view, vw, vh, items, item_count,
                                     emit_cutoff, first_vis, !first_vis,
                                     first_vis ? &cache->prefetch_cursor[0] : &cache->prefetch_near_cursor,
                                     reqs, req_cap, &rc);
        if (!first_vis)
            (void)assemble_prefetch_pass(cache, vfs, view, vw, vh, items, item_count,
                                         emit_cutoff, 0, 0, &cache->prefetch_cursor[1],
                                         reqs, req_cap, &rc);
    }
    *out_req_count = rc;
    return 0;
}
