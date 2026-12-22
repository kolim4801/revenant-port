/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include "sim/endless.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fmt/def.h"
#include "sim/coop.h"
#include "sim/walkmap.h"

#define E(name) RVN_ENDLESS_ERR_##name
#define FLOOR_CELLS (RVN_EFLOOR_W * RVN_EFLOOR_H)
#define CHUNKS RVN_EFLOOR_GRID_CHUNKS
#define ALL_CONN (RVN_CONN_N | RVN_CONN_E | RVN_CONN_S | RVN_CONN_W)

static const char *const tilesets[] = {
    "Cave", "Dungeon", "Labyrinth", "Ruins", "Keep", "Tower", "Arakna"
};
static const char *const roles[] = {
    "entrance", "corridor", "chamber", "guardian", "exit", "fallback"
};
static const int32_t dirs[][2] = {{0, -1}, {1, 0}, {0, 1}, {-1, 0}};

const char *rvn_endless_tileset_name(enum rvn_endless_tileset ts)
{
    return (unsigned)ts < RVN_ETILE_COUNT ? tilesets[ts] : NULL;
}

/* Return min(base + count * step, cap) without overflowing either operation. */
static int32_t scale(uint64_t base, uint64_t count, uint64_t step, uint64_t cap)
{
    if (base >= cap || (step && count > (cap - base) / step))
        return (int32_t)cap;
    return (int32_t)(base + count * step);
}

static uint32_t waystone_reward(uint32_t mods)
{
    return 15u * !!(mods & RVN_WAYSTONE_CURSED_LIGHT) +
           20u * !!(mods & RVN_WAYSTONE_HASTE) +
           25u * !!(mods & RVN_WAYSTONE_EXTRA_ELITES) +
           20u * !!(mods & RVN_WAYSTONE_FORTIFIED);
}

void rvn_endless_depth_scale(enum rvn_endless_tier tier, uint32_t floor_depth,
    uint32_t mods, struct rvn_endless_depth_stats *out)
{
    if (!out) return;
    struct rvn_endless_tier_scaling base;
    rvn_endless_tier_scaling(tier, &base);
    const uint64_t depth = floor_depth ? (uint64_t)floor_depth - 1u : 0;
    const unsigned cursed = !!(mods & RVN_WAYSTONE_CURSED_LIGHT);
    const unsigned haste = !!(mods & RVN_WAYSTONE_HASTE);
    const unsigned elites = !!(mods & RVN_WAYSTONE_EXTRA_ELITES);
    const unsigned fortified = !!(mods & RVN_WAYSTONE_FORTIFIED);
    *out = (struct rvn_endless_depth_stats){
        .monster_level = scale(base.max_ilvl, depth, 1, 250000),
        .monster_hp_pct = scale((uint64_t)base.monster_hp_pct + 15u * cursed +
                                10u * elites + 50u * fortified, depth, 12, 5000000),
        .monster_dmg_pct = scale((uint64_t)base.monster_dmg_pct + 10u * cursed +
                                 25u * haste + 10u * fortified, depth, 5, 100000),
        .magic_find_pct = scale(waystone_reward(mods), depth, 3, 2500),
        .talisman_tier_bonus = scale(cursed + haste + elites + fortified, depth / 15, 1, 3),
        .elite_pack_bonus = scale(2u * elites, depth / 10, 1, 6),
        .cursed_lighting = (uint8_t)cursed
    };
}

enum rvn_endless_err rvn_endless_make_waystone(uint32_t floor_depth, uint32_t mods,
    struct rvn_endless_item *out)
{
    if (!out) return E(ARG);
    *out = (struct rvn_endless_item){
        .base_type_id = RVN_ENDLESS_WAYSTONE_BASE_ID,
        .base_class = RVN_EBASE_WAYSTONE,
        .rarity = RVN_RARITY_MAGIC,
        .ilvl = (uint8_t)scale(floor_depth ? floor_depth : 1, 0, 0, 99),
        .flags = (uint8_t)(mods & 0xFFu),
        .affix_count = 1,
        .affixes = {{.affix_id = 97, .kind = RVN_AFFIX_MAGIC_FIND,
                     .value = (int32_t)waystone_reward(mods)}},
        .name = "Waystone"
    };
    return RVN_ENDLESS_OK;
}

void rvn_endless_pool_init(struct rvn_endless_template_pool *pool)
{
    if (pool) *pool = (struct rvn_endless_template_pool){0};
}

void rvn_endless_pool_free(struct rvn_endless_template_pool *pool)
{
    if (!pool) return;
    free(pool->templates);
    rvn_endless_pool_init(pool);
}

/* Only declared connectors open the four central border cells. */
static unsigned border_mask(unsigned x, unsigned y)
{
    return (y == 0 ? RVN_CONN_N : 0) |
           (x == RVN_ETPL_W - 1 ? RVN_CONN_E : 0) |
           (y == RVN_ETPL_H - 1 ? RVN_CONN_S : 0) |
           (x == 0 ? RVN_CONN_W : 0);
}

static int door_cell(unsigned x, unsigned y, unsigned mask)
{
    return ((mask & (RVN_CONN_N | RVN_CONN_S)) && x >= 6 && x <= 9) ||
           ((mask & (RVN_CONN_E | RVN_CONN_W)) && y >= 6 && y <= 9);
}

/* TEMPLATE "name" BEGIN, then id, tileset, role, conn_mask, optional fallback,
 * and sixteen row statements containing sixteen binary walkability digits. */
static char default_def[RVN_ETILE_COUNT * 6u * 640u];
static pthread_once_t default_once = PTHREAD_ONCE_INIT;

static void build_default_def(void)
{
    size_t used = 0;
    for (unsigned ts = 0; ts < RVN_ETILE_COUNT; ++ts) {
        for (unsigned role = 0; role <= RVN_EROOM_FALLBACK; ++role) {
            unsigned mask = role == RVN_EROOM_FALLBACK ? 0u : ALL_CONN;
            int n = snprintf(default_def + used, sizeof default_def - used,
                "TEMPLATE \"%s %s\" BEGIN\nid %u\ntileset %s\nrole %s\n"
                "conn_mask %u\nfallback %u\n",
                tilesets[ts], roles[role], ts * 6u + role + 1u, tilesets[ts],
                roles[role], mask, role == RVN_EROOM_FALLBACK ? 1u : 0u);
            if (n < 0 || (size_t)n >= sizeof default_def - used) goto overflow;
            used += (size_t)n;
            for (unsigned y = 0; y < RVN_ETPL_H; ++y) {
                char row[RVN_ETPL_W + 1] = {0};
                for (unsigned x = 0; x < RVN_ETPL_W; ++x) {
                    unsigned border = border_mask(x, y);
                    int open = border ? door_cell(x, y, border & mask) : 1;
                    /* Place obstacles in the corners, keeping central lanes open. */
                    if (!border && role != RVN_EROOM_FALLBACK &&
                        (x < 5 || x > 10) && (y < 5 || y > 10) &&
                        ((x * 3u + y * 5u + ts + role * 2u) % 11u == 0))
                        open = 0;
                    row[x] = open ? '1' : '0';
                }
                n = snprintf(default_def + used, sizeof default_def - used, "row \"%s\"\n", row);
                if (n < 0 || (size_t)n >= sizeof default_def - used) goto overflow;
                used += (size_t)n;
            }
            if (sizeof default_def - used < sizeof "END\n") goto overflow;
            memcpy(default_def + used, "END\n", sizeof "END\n");
            used += sizeof "END\n" - 1;
        }
    }
    return;

overflow:
    default_def[0] = '\0';
}

const char *rvn_endless_default_templates_def(void)
{
    (void)pthread_once(&default_once, build_default_def);
    return default_def;
}

static int token_index(const char *text, const char *const *names, unsigned count)
{
    for (unsigned i = 0; i < count; ++i)
        if (!strcmp(text, names[i])) return (int)i;
    return -1;
}

static int read_uint(const char *text, uint32_t *out)
{
    uint32_t value = 0;
    if (!*text) return 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9') return 0;
        uint32_t digit = (uint32_t)(*text - '0');
        if (value > (UINT32_MAX - digit) / 10u) return 0;
        value = value * 10u + digit;
    }
    *out = value;
    return 1;
}

static int read_template(const struct rvn_def *def, const struct rvn_def_node *block,
                         struct rvn_endless_template *tpl)
{
    static const char *const keys[] = {"id", "tileset", "role", "conn_mask", "fallback", "row"};
    if (block->kind != RVN_DEF_NODE_BLOCK || block->tok_count != 2 ||
        strcmp(rvn_def_tok_text(def, block->first_tok), "TEMPLATE")) return 0;
    const char *name = rvn_def_tok_text(def, block->first_tok + 1);
    size_t len = strlen(name);
    if (!len || len >= sizeof tpl->name) return 0;
    memcpy(tpl->name, name, len + 1);

    unsigned fields = 0, rows = 0;
    for (uint32_t i = block->first_child; i != UINT32_MAX; i = def->nodes[i].next_sibling) {
        const struct rvn_def_node *node = &def->nodes[i];
        if (node->kind != RVN_DEF_NODE_STMT || node->tok_count != 2) return 0;
        int key = token_index(rvn_def_tok_text(def, node->first_tok),
                              keys, sizeof keys / sizeof keys[0]);
        const char *value = rvn_def_tok_text(def, node->first_tok + 1);
        if (key < 0 || (fields & (1u << key))) return 0;
        if (key == 5) {
            if (rows >= RVN_ETPL_H || strlen(value) != RVN_ETPL_W) return 0;
            for (unsigned x = 0; x < RVN_ETPL_W; ++x) {
                if (value[x] != '0' && value[x] != '1') return 0;
                tpl->cells[rows][x] = (uint8_t)(value[x] - '0');
            }
            ++rows;
            continue;
        }
        fields |= 1u << key;
        if (key == 1 || key == 2) {
            int index = key == 1 ? token_index(value, tilesets, RVN_ETILE_COUNT) :
                                  token_index(value, roles, sizeof roles / sizeof roles[0]);
            if (index < 0) return 0;
            if (key == 1) tpl->tileset = (uint8_t)index;
            else tpl->role = (uint8_t)index;
            continue;
        }
        uint32_t number;
        if (!read_uint(value, &number)) return 0;
        if (key == 0) tpl->id = number;
        else if (key == 3 && number <= ALL_CONN) tpl->conn_mask = (uint8_t)number;
        else if (key == 4 && number <= 1) tpl->is_fallback = (uint8_t)number;
        else return 0;
    }
    return (fields & 15u) == 15u && rows == RVN_ETPL_H;
}

enum rvn_endless_err rvn_endless_pool_load_buf(struct rvn_endless_template_pool *pool,
    const uint8_t *buf, size_t len)
{
    if (!pool || !buf) return E(ARG);
    if (len > RVN_DEF_MAX_BYTES) return E(LIMIT);
    if (!len || memchr(buf, 0, len)) return E(FORMAT);
    struct rvn_def def;
    rvn_def_init(&def);
    switch (rvn_def_parse(buf, len, 0, &def)) {
    case RVN_DEF_OK: break;
    case RVN_DEF_ERR_OOM: return E(OOM);
    case RVN_DEF_ERR_LIMIT: return E(LIMIT);
    default: return E(FORMAT);
    }

    struct rvn_endless_template_pool next = {.cap = RVN_ENDLESS_MAX_TEMPLATES};
    next.templates = calloc(next.cap, sizeof *next.templates);
    enum rvn_endless_err err = next.templates ? RVN_ENDLESS_OK : E(OOM);
    for (uint32_t i = def.nodes[0].first_child; !err && i != UINT32_MAX;
         i = def.nodes[i].next_sibling) {
        if (next.count == next.cap) err = E(LIMIT);
        else if (!read_template(&def, &def.nodes[i], &next.templates[next.count])) err = E(FORMAT);
        else ++next.count;
    }
    rvn_def_free(&def);
    if (!err) err = rvn_endless_pool_validate(&next, NULL, 0);
    if (!err) {
        rvn_endless_pool_free(pool);
        *pool = next;
    } else {
        rvn_endless_pool_free(&next);
    }
    return err;
}

enum rvn_endless_err rvn_endless_pool_load_default(struct rvn_endless_template_pool *pool)
{
    const char *def = rvn_endless_default_templates_def();
    return rvn_endless_pool_load_buf(pool, (const uint8_t *)def, strlen(def));
}

enum rvn_endless_err rvn_endless_pool_load_vfs(struct rvn_endless_template_pool *pool,
    const struct rvn_vfs *vfs, const char *path)
{
    if (!pool || !vfs || !path || !*path) return E(ARG);
    uint8_t *buf;
    size_t len;
    switch (rvn_vfs_read(vfs, path, RVN_DEF_MAX_BYTES, &buf, &len)) {
    case RVN_VFS_OK: break;
    case RVN_VFS_ERR_OOM: return E(OOM);
    case RVN_VFS_ERR_LIMIT: return E(LIMIT);
    case RVN_VFS_ERR_FORMAT: return E(FORMAT);
    default: return E(IO);
    }
    enum rvn_endless_err err = rvn_endless_pool_load_buf(pool, buf, len);
    free(buf);
    return err;
}

static int pool_has_storage(const struct rvn_endless_template_pool *pool)
{
    return pool && pool->templates && pool->count &&
           pool->count <= pool->cap && pool->count <= RVN_ENDLESS_MAX_TEMPLATES;
}

uint64_t rvn_endless_pool_hash(const struct rvn_endless_template_pool *pool)
{
    if (!pool_has_storage(pool)) return 0;
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_u32(&hash, pool->count);
    for (uint32_t i = 0; i < pool->count; ++i) {
        const struct rvn_endless_template *tpl = &pool->templates[i];
        const char *end = memchr(tpl->name, 0, sizeof tpl->name);
        if (!end) return 0;
        size_t len = (size_t)(end - tpl->name);
        rvn_hash_u32(&hash, tpl->id);
        rvn_hash_u32(&hash, tpl->tileset);
        rvn_hash_u32(&hash, tpl->role);
        rvn_hash_u32(&hash, tpl->conn_mask);
        rvn_hash_u32(&hash, tpl->is_fallback);
        rvn_hash_u32(&hash, (uint32_t)len);
        rvn_hash_bytes(&hash, tpl->name, len);
        rvn_hash_bytes(&hash, tpl->cells, sizeof tpl->cells);
    }
    return rvn_hash_digest(&hash);
}

static void stitch_diag(char *diag, size_t cap, const char *message)
{
    if (diag && cap) snprintf(diag, cap, "%s", message);
}

static int template_geometry(const struct rvn_endless_template *tpl)
{
    unsigned interior = 0, first = 0;
    for (unsigned y = 0; y < RVN_ETPL_H; ++y) {
        for (unsigned x = 0; x < RVN_ETPL_W; ++x) {
            unsigned border = border_mask(x, y);
            unsigned cell = tpl->cells[y][x];
            if (cell > 1 || (border && cell != (unsigned)door_cell(x, y, border & tpl->conn_mask)))
                return 0;
            if (!border && cell) {
                if (!interior) first = y * RVN_ETPL_W + x;
                ++interior;
            }
        }
    }
    if (!tpl->is_fallback) return interior >= 4;
    if (!interior) return 0;

    uint8_t seen[RVN_ETPL_H][RVN_ETPL_W] = {{0}};
    uint16_t queue[RVN_ETPL_H * RVN_ETPL_W] = {(uint16_t)first};
    unsigned tail = 1;
    seen[first / RVN_ETPL_W][first % RVN_ETPL_W] = 1;
    for (unsigned head = 0; head < tail; ++head) {
        for (unsigned d = 0; d < 4; ++d) {
            int32_t x = (int32_t)(queue[head] % RVN_ETPL_W) + dirs[d][0];
            int32_t y = (int32_t)(queue[head] / RVN_ETPL_W) + dirs[d][1];
            if (x <= 0 || y <= 0 || x >= (int32_t)RVN_ETPL_W - 1 ||
                y >= (int32_t)RVN_ETPL_H - 1 || seen[y][x] || !tpl->cells[y][x])
                continue;
            seen[y][x] = 1;
            queue[tail++] = (uint16_t)(y * (int32_t)RVN_ETPL_W + x);
        }
    }
    return tail == interior;
}

enum rvn_endless_err rvn_endless_pool_validate(
    const struct rvn_endless_template_pool *pool, char *diag, size_t diag_cap)
{
    stitch_diag(diag, diag_cap, "");
    if (!pool_has_storage(pool)) {
        stitch_diag(diag, diag_cap, "Missing or invalid template pool storage");
        return E(ARG);
    }

    unsigned role_masks[RVN_ETILE_COUNT] = {0};
    uint8_t fallback[RVN_ETILE_COUNT] = {0};
    for (uint32_t i = 0; i < pool->count; ++i) {
        const struct rvn_endless_template *tpl = &pool->templates[i];
        const char *problem = NULL;
        if (!tpl->id || !tpl->name[0] || !memchr(tpl->name, 0, sizeof tpl->name) ||
            tpl->tileset >= RVN_ETILE_COUNT || tpl->role > RVN_EROOM_FALLBACK ||
            tpl->conn_mask > ALL_CONN)
            problem = "invalid metadata";
        for (uint32_t j = 0; j < i && !problem; ++j)
            if (tpl->id == pool->templates[j].id) problem = "duplicate ID";
        if (!problem && !template_geometry(tpl)) problem = "invalid walkability or doorway";
        if (problem) {
            if (diag && diag_cap)
                snprintf(diag, diag_cap, "Template %lu has %s", (unsigned long)i, problem);
            return E(FORMAT);
        }
        if (tpl->is_fallback) fallback[tpl->tileset] = 1;
        else role_masks[tpl->tileset] |= 1u << tpl->role;
    }

    const unsigned required = (1u << RVN_EROOM_ENTRANCE) |
                              (1u << RVN_EROOM_GUARDIAN) | (1u << RVN_EROOM_EXIT);
    const unsigned route = (1u << RVN_EROOM_CORRIDOR) | (1u << RVN_EROOM_CHAMBER);
    for (unsigned ts = 0; ts < RVN_ETILE_COUNT; ++ts) {
        if (fallback[ts] && (role_masks[ts] & required) == required &&
            (role_masks[ts] & route))
            continue;
        if (diag && diag_cap)
            snprintf(diag, diag_cap, "%s is missing %s templates", tilesets[ts],
                     fallback[ts] ? "stitchable room" : "fallback");
        return E(FORMAT);
    }
    return RVN_ENDLESS_OK;
}

static int floor_walkable(const struct rvn_endless_floor *floor, int32_t x, int32_t y)
{
    return (uint32_t)x < RVN_EFLOOR_W && (uint32_t)y < RVN_EFLOOR_H &&
           floor->cells[y][x] == 1;
}

static int same_tile(struct rvn_endless_pt a, struct rvn_endless_pt b)
{
    return a.gx == b.gx && a.gy == b.gy;
}

static int32_t tile_center(int32_t axis)
{
    return axis * RVN_WALK_CELL_SIZE + RVN_WALK_CELL_SIZE / 2;
}

static unsigned tile_index(struct rvn_endless_pt pt)
{
    return (unsigned)pt.gy * RVN_EFLOOR_W + (unsigned)pt.gx;
}

static int tile_has_leash_clearance(const struct rvn_endless_floor *floor,
    const struct rvn_coop_world *cw, int32_t gx, int32_t gy)
{
    if (!floor_walkable(floor, gx, gy)) return 0;
    int32_t cam_x = tile_center(gx), cam_y = tile_center(gy);
    uint8_t queue[9] = {4};
    unsigned seen = 1u << 4, tail = 1;
    for (unsigned head = 0; head < tail; ++head) {
        for (unsigned d = 0; d < 4; ++d) {
            int32_t x = queue[head] % 3 + dirs[d][0];
            int32_t y = queue[head] / 3 + dirs[d][1];
            if ((uint32_t)x >= 3 || (uint32_t)y >= 3) continue;
            unsigned pos = (unsigned)(y * 3 + x);
            int32_t tx = gx + x - 1, ty = gy + y - 1;
            if ((seen & (1u << pos)) || !floor_walkable(floor, tx, ty) ||
                !rvn_coop_world_in_view(cw, cam_x, cam_y, tile_center(tx), tile_center(ty), 1))
                continue;
            seen |= 1u << pos;
            queue[tail++] = (uint8_t)pos;
            if (tail == RVN_ENDLESS_MAX_SEATS) return 1;
        }
    }
    return 0;
}

struct floor_validation {
    struct rvn_walkmap wm;
    struct rvn_coop_world coop;
    uint8_t clearance[FLOOR_CELLS];
    uint16_t distance[FLOOR_CELLS], queue[FLOOR_CELLS];
};

static void floor_distances(struct floor_validation *v, unsigned from)
{
    memset(v->distance, 0, sizeof v->distance);
    v->queue[0] = (uint16_t)from;
    v->distance[from] = 1;
    unsigned tail = 1;
    for (unsigned head = 0; head < tail; ++head) {
        unsigned here = v->queue[head];
        for (unsigned d = 0; d < 4; ++d) {
            int32_t x = (int32_t)(here % RVN_EFLOOR_W) + dirs[d][0];
            int32_t y = (int32_t)(here / RVN_EFLOOR_W) + dirs[d][1];
            if ((uint32_t)x >= RVN_EFLOOR_W || (uint32_t)y >= RVN_EFLOOR_H) continue;
            unsigned next = tile_index((struct rvn_endless_pt){x, y});
            if (!v->clearance[next] || v->distance[next]) continue;
            v->distance[next] = (uint16_t)(v->distance[here] + 1);
            v->queue[tail++] = (uint16_t)next;
        }
    }
}

static int floor_borders_match(const struct rvn_endless_floor *floor)
{
    for (unsigned chunk = 1; chunk < CHUNKS; ++chunk) {
        unsigned x = chunk * RVN_ETPL_W, y = chunk * RVN_ETPL_H;
        for (unsigned row = 0; row < RVN_EFLOOR_H; ++row) {
            uint8_t open = floor->cells[row][x];
            unsigned door = row % RVN_ETPL_H;
            unsigned center = row - door + 6;
            if (open != floor->cells[row][x - 1] ||
                open != (door >= 6 && door <= 9 ? floor->cells[center][x] : 0))
                return 0;
        }
        for (unsigned col = 0; col < RVN_EFLOOR_W; ++col) {
            uint8_t open = floor->cells[y][col];
            unsigned door = col % RVN_ETPL_W;
            unsigned center = col - door + 6;
            if (open != floor->cells[y - 1][col] ||
                open != (door >= 6 && door <= 9 ? floor->cells[y][center] : 0))
                return 0;
        }
    }
    return 1;
}

static int seat_tiles_valid(const struct rvn_endless_floor *floor,
    const struct rvn_coop_world *cw, int32_t cam_x, int32_t cam_y)
{
    for (unsigned i = 0; i < RVN_ENDLESS_MAX_SEATS; ++i) {
        struct rvn_endless_pt pt = floor->seat_spawns[i];
        const struct rvn_walker *walker = &cw->seats[i].nav.walker;
        if (!floor_walkable(floor, pt.gx, pt.gy) ||
            !rvn_coop_world_in_view(cw, cam_x, cam_y, tile_center(pt.gx), tile_center(pt.gy), 1) ||
            !rvn_coop_world_in_view(cw, cam_x, cam_y, walker->x, walker->y, walker->z))
            return 0;
        for (unsigned j = 0; j < i; ++j)
            if (same_tile(pt, floor->seat_spawns[j])) return 0;
    }
    return 1;
}

/* Return the route length in tiles, zero for invalid geometry, or -1 on OOM. */
static int validate_candidate_floor(const struct rvn_endless_floor *floor,
    char *diag, size_t diag_cap)
{
    if (!floor_borders_match(floor)) {
        stitch_diag(diag, diag_cap, "Candidate chunk doorways do not match");
        return 0;
    }

    struct floor_validation *v = calloc(1, sizeof *v);
    if (!v) {
        stitch_diag(diag, diag_cap, "Could not allocate floor validation workspace");
        return -1;
    }
    rvn_walkmap_init(&v->wm);
    enum rvn_walk_err walk_err = rvn_walkmap_stamp_grid(&v->wm, 0, 0, 0, 0, 0, 0,
        &floor->cells[0][0], RVN_EFLOOR_W, RVN_EFLOOR_H);
    const char *failure = "Could not stamp the floor walkmap";
    int length = walk_err == RVN_WALK_ERR_OOM ? -1 : 0;
    if (walk_err != RVN_WALK_OK) goto done;

    int32_t cam_x = tile_center(floor->entrance.gx);
    int32_t cam_y = tile_center(floor->entrance.gy);
    failure = "Entrance cannot spawn four distinct seats inside the shared viewport";
    if (rvn_coop_world_begin(&v->coop, &v->wm, 0, cam_x, cam_y, 1,
                             (1u << RVN_ENDLESS_MAX_SEATS) - 1u, 640, 480, 16, 24) ||
        !seat_tiles_valid(floor, &v->coop, cam_x, cam_y))
        goto done;

    for (int32_t y = 0; y < (int32_t)RVN_EFLOOR_H; ++y)
        for (int32_t x = 0; x < (int32_t)RVN_EFLOOR_W; ++x)
            v->clearance[tile_index((struct rvn_endless_pt){x, y})] =
                (uint8_t)tile_has_leash_clearance(floor, &v->coop, x, y);

    const struct rvn_endless_pt route[] = {
        floor->entrance, floor->guardian_arena, floor->guardian_spawn, floor->exit_tile
    };
    failure = "Floor route or rewards lack four-seat leash clearance";
    for (unsigned i = 0; i < sizeof route / sizeof route[0]; ++i) {
        if (!floor_walkable(floor, route[i].gx, route[i].gy) ||
            !v->clearance[tile_index(route[i])])
            goto done;
    }
    unsigned steps = 0;
    for (unsigned i = 1; i < sizeof route / sizeof route[0]; ++i) {
        floor_distances(v, tile_index(route[i - 1]));
        unsigned distance = v->distance[tile_index(route[i])];
        if (!distance) goto done;
        steps += distance - 1;
    }
    if (!floor_walkable(floor, floor->waystone_drop_tile.gx, floor->waystone_drop_tile.gy) ||
        !v->distance[tile_index(floor->waystone_drop_tile)])
        goto done;
    for (unsigned i = 0; i < RVN_ENDLESS_FLOOR_MAX_LOOT; ++i)
        if (!floor_walkable(floor, floor->loot_tiles[i].gx, floor->loot_tiles[i].gy) ||
            !v->distance[tile_index(floor->loot_tiles[i])])
            goto done;
    length = (int)(steps + 1);
    failure = NULL;

done:
    if (failure) stitch_diag(diag, diag_cap, failure);
    rvn_walkmap_free(&v->wm);
    free(v);
    return length;
}

static uint64_t elapsed_us(struct timespec start)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    int64_t seconds = now.tv_sec - start.tv_sec;
    long nanos = now.tv_nsec - start.tv_nsec;
    if (nanos < 0) {
        --seconds;
        nanos += 1000000000L;
    }
    return (uint64_t)seconds * 1000000u + (uint64_t)nanos / 1000u;
}

static void stamp_chunk(struct rvn_endless_floor *floor,
    const struct rvn_endless_template *tpl, unsigned cx, unsigned cy)
{
    for (unsigned y = 0; y < RVN_ETPL_H; ++y)
        memcpy(&floor->cells[cy * RVN_ETPL_H + y][cx * RVN_ETPL_W],
               tpl->cells[y], sizeof tpl->cells[y]);
    floor->chunk_ids[cy][cx] = tpl->id;
}

static const struct rvn_endless_template *pick_chunk(
    const struct rvn_endless_template_pool *pool, enum rvn_endless_tileset ts,
    unsigned roles_allowed, unsigned known, unsigned wanted, struct rvn_rng *rng)
{
    const struct rvn_endless_template *choices[RVN_ENDLESS_MAX_TEMPLATES];
    uint32_t count = 0;
    int best_match = 0;
    for (uint32_t i = 0; i < pool->count; ++i) {
        const struct rvn_endless_template *tpl = &pool->templates[i];
        if (tpl->tileset != ts || tpl->is_fallback ||
            !(roles_allowed & (1u << tpl->role)))
            continue;
        int match = (tpl->conn_mask & known) == wanted;
        if (match < best_match) continue;
        if (match > best_match) {
            count = 0;
            best_match = match;
        }
        choices[count++] = tpl;
    }
    return choices[rvn_rng_below(rng, count)];
}

static void place_loot(struct rvn_endless_floor *floor, int32_t x0, int32_t y0,
    int32_t width)
{
    unsigned count = 0;
    for (int32_t y = y0; y < y0 + width; ++y) {
        for (int32_t x = x0; x < x0 + width; ++x) {
            struct rvn_endless_pt pt = {x, y};
            if (!floor_walkable(floor, x, y) || same_tile(pt, floor->waystone_drop_tile) ||
                same_tile(pt, floor->guardian_arena) || same_tile(pt, floor->guardian_spawn))
                continue;
            floor->loot_tiles[count++] = pt;
            if (count == RVN_ENDLESS_FLOOR_MAX_LOOT) return;
        }
    }
}

static void assemble_candidate(struct rvn_endless_floor *floor,
    const struct rvn_endless_template_pool *pool, enum rvn_endless_tileset ts,
    struct rvn_rng *rng)
{
    unsigned guardian_x = 1u + rvn_rng_below(rng, 2), guardian_y = 3u - guardian_x;
    uint8_t masks[CHUNKS][CHUNKS] = {{0}};
    for (unsigned cy = 0; cy < CHUNKS; ++cy) {
        for (unsigned cx = 0; cx < CHUNKS; ++cx) {
            unsigned roles_allowed = (1u << RVN_EROOM_CORRIDOR) | (1u << RVN_EROOM_CHAMBER);
            if (cx == 0 && cy == 0) roles_allowed = 1u << RVN_EROOM_ENTRANCE;
            if (cx == guardian_x && cy == guardian_y) roles_allowed = 1u << RVN_EROOM_GUARDIAN;
            if (cx == 2 && cy == 2) roles_allowed = 1u << RVN_EROOM_EXIT;
            unsigned known = (cy ? RVN_CONN_N : 0) | (cx ? RVN_CONN_W : 0);
            unsigned wanted = 0;
            if (cy && (masks[cy - 1][cx] & RVN_CONN_S)) wanted |= RVN_CONN_N;
            if (cx && (masks[cy][cx - 1] & RVN_CONN_E)) wanted |= RVN_CONN_W;
            const struct rvn_endless_template *tpl = pick_chunk(pool, ts, roles_allowed,
                                                               known, wanted, rng);
            stamp_chunk(floor, tpl, cx, cy);
            masks[cy][cx] = tpl->conn_mask;
        }
    }
    int32_t gx = (int32_t)(guardian_x * RVN_ETPL_W);
    int32_t gy = (int32_t)(guardian_y * RVN_ETPL_H);
    floor->entrance = (struct rvn_endless_pt){7, 7};
    floor->guardian_arena = (struct rvn_endless_pt){gx + 7, gy + 7};
    floor->guardian_spawn = (struct rvn_endless_pt){gx + 8, gy + 8};
    floor->exit_tile = (struct rvn_endless_pt){39, 39};
    floor->waystone_drop_tile = (struct rvn_endless_pt){gx + 9, gy + 8};
    place_loot(floor, gx + 5, gy + 5, 6);
}

enum rvn_endless_err rvn_endless_stitch_floor(
    const struct rvn_endless_template_pool *pool, enum rvn_endless_tileset ts,
    enum rvn_endless_tier tier, uint64_t world_seed, uint32_t floor_depth,
    uint32_t waystone_mods, uint8_t force_fail_attempts,
    struct rvn_endless_floor *out, char *diag, size_t diag_cap)
{
    struct timespec start;
    int timed = clock_gettime(CLOCK_MONOTONIC, &start) == 0;
    enum rvn_endless_err err = rvn_endless_pool_validate(pool, diag, diag_cap);
    if (err) return err;
    if ((unsigned)ts >= RVN_ETILE_COUNT || (unsigned)tier > RVN_ENDLESS_TIER_HELL ||
        !out || !floor_depth) return E(ARG);

    struct rvn_endless_floor *cand = calloc(1, sizeof *cand);
    if (!cand) return E(OOM);
    uint32_t attempt = 0;
    int length = 0;
    for (; attempt < RVN_ENDLESS_STITCH_MAX_ATTEMPTS; ++attempt) {
        if (attempt < force_fail_attempts) continue;
        memset(cand, 0, sizeof *cand);
        struct rvn_rng rng;
        rvn_rng_seed(&rng, ((uint64_t)floor_depth << 32) | attempt);
        rvn_rng_seed(&rng, world_seed ^ rvn_rng_next(&rng));
        assemble_candidate(cand, pool, ts, &rng);
        for (int32_t i = 0; i < (int32_t)RVN_ENDLESS_MAX_SEATS; ++i)
            cand->seat_spawns[i] = (struct rvn_endless_pt){7 + i % 2, 7 + i / 2};
        length = validate_candidate_floor(cand, diag, diag_cap);
        if (length != 0) break;
    }
    if (attempt == RVN_ENDLESS_STITCH_MAX_ATTEMPTS) {
        const struct rvn_endless_template *fb = pool->templates;
        while (fb->tileset != ts || !fb->is_fallback) ++fb;
        memset(cand, 0, sizeof *cand);
        stamp_chunk(cand, fb, 1, 1);
        cand->used_fallback = 1;
        cand->entrance = (struct rvn_endless_pt){20, 20};
        for (int32_t i = 0; i < (int32_t)RVN_ENDLESS_MAX_SEATS; ++i)
            cand->seat_spawns[i] = (struct rvn_endless_pt){20 + i % 2, 20 + i / 2};
        cand->guardian_arena = (struct rvn_endless_pt){23, 23};
        cand->guardian_spawn = (struct rvn_endless_pt){24, 24};
        cand->exit_tile = (struct rvn_endless_pt){27, 27};
        cand->waystone_drop_tile = (struct rvn_endless_pt){25, 24};
        place_loot(cand, 17, 17, 14);
        length = validate_candidate_floor(cand, diag, diag_cap);
    }
    if (length > 0) {
        cand->route_len = (uint32_t)length;
        cand->attempt_used = attempt;
        cand->attempt_failures = (uint8_t)attempt;
        cand->world_seed = world_seed;
        cand->floor_depth = floor_depth;
        cand->waystone_mods = waystone_mods;
        cand->tileset = (uint8_t)ts;
        rvn_endless_depth_scale(tier, floor_depth, waystone_mods, &cand->scaling);
        cand->gen_elapsed_us = timed ? elapsed_us(start) : 0;
        *out = *cand;
        stitch_diag(diag, diag_cap, "");
    } else {
        err = length < 0 ? E(OOM) : E(STITCH_FAILED);
    }
    free(cand);
    return err;
}

static void hash_tile(struct rvn_hash *hash, struct rvn_endless_pt pt)
{
    rvn_hash_u32(hash, (uint32_t)pt.gx);
    rvn_hash_u32(hash, (uint32_t)pt.gy);
}

uint64_t rvn_endless_floor_digest(const struct rvn_endless_floor *floor)
{
    if (!floor) return 0;
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_u64(&hash, floor->world_seed);
    rvn_hash_u32(&hash, floor->floor_depth);
    rvn_hash_u32(&hash, floor->waystone_mods);
    rvn_hash_u32(&hash, floor->attempt_used);
    rvn_hash_u32(&hash, floor->tileset);
    rvn_hash_u32(&hash, floor->used_fallback);
    rvn_hash_u32(&hash, floor->attempt_failures);
    rvn_hash_bytes(&hash, floor->cells, sizeof floor->cells);
    hash_tile(&hash, floor->entrance);
    for (unsigned i = 0; i < RVN_ENDLESS_MAX_SEATS; ++i) hash_tile(&hash, floor->seat_spawns[i]);
    hash_tile(&hash, floor->guardian_spawn);
    hash_tile(&hash, floor->guardian_arena);
    hash_tile(&hash, floor->exit_tile);
    hash_tile(&hash, floor->waystone_drop_tile);
    for (unsigned i = 0; i < RVN_ENDLESS_FLOOR_MAX_LOOT; ++i) hash_tile(&hash, floor->loot_tiles[i]);
    rvn_hash_u32(&hash, floor->route_len);
    for (unsigned y = 0; y < CHUNKS; ++y)
        for (unsigned x = 0; x < CHUNKS; ++x)
            rvn_hash_u32(&hash, floor->chunk_ids[y][x]);
    const struct rvn_endless_depth_stats *scaling = &floor->scaling;
    rvn_hash_u32(&hash, (uint32_t)scaling->monster_level);
    rvn_hash_u32(&hash, (uint32_t)scaling->monster_hp_pct);
    rvn_hash_u32(&hash, (uint32_t)scaling->monster_dmg_pct);
    rvn_hash_u32(&hash, (uint32_t)scaling->magic_find_pct);
    rvn_hash_u32(&hash, (uint32_t)scaling->talisman_tier_bonus);
    rvn_hash_u32(&hash, (uint32_t)scaling->elite_pack_bonus);
    rvn_hash_u32(&hash, scaling->cursed_lighting);
    return rvn_hash_digest(&hash);
}

enum rvn_endless_err rvn_endless_enter_floor(const char *save_root_opt,
    struct rvn_endless_session *s, struct rvn_endless_char *activator,
    uint32_t waystone_bag_idx, const struct rvn_endless_template_pool *pool,
    enum rvn_endless_tileset ts, struct rvn_rng *rng, uint8_t force_fail_attempts,
    struct rvn_endless_floor *out_floor, char *diag, size_t diag_cap)
{
    stitch_diag(diag, diag_cap, "");
    if (!s || !activator || !pool || !rng || !out_floor ||
        (!s->is_ranked && (!save_root_opt || !*save_root_opt)) ||
        activator->bag_count > RVN_ENDLESS_CHAR_BAG_CAP)
        return E(ARG);
    enum rvn_endless_err err = rvn_endless_admit_seat(s, activator);
    if (err) return err;
    if (!s->is_ranked) {
        unsigned seat = 0;
        for (; seat < RVN_ENDLESS_MAX_SEATS; ++seat)
            if ((s->active_seat_mask & (1u << seat)) &&
                s->seat_char_ids[seat] == activator->char_id)
                break;
        if (seat == RVN_ENDLESS_MAX_SEATS) return E(ARG);
    }
    if (waystone_bag_idx >= activator->bag_count ||
        activator->bag[waystone_bag_idx].base_class != RVN_EBASE_WAYSTONE)
        return E(RECIPE);
    if (s->active_floor_depth == UINT32_MAX) return E(LIMIT);

    struct rvn_endless_floor *floor_tmp = malloc(sizeof *floor_tmp);
    if (!floor_tmp) return E(OOM);
    err = rvn_endless_stitch_floor(pool, ts, s->ascension_tier, s->world_seed,
        s->active_floor_depth + 1u, activator->bag[waystone_bag_idx].flags,
        force_fail_attempts, floor_tmp, diag, diag_cap);
    if (err) {
        free(floor_tmp);
        return err;
    }

    struct rvn_endless_session *next_s = malloc(sizeof *next_s);
    struct rvn_endless_char *next_ch = malloc(sizeof *next_ch);
    err = E(OOM);
    if (next_s && next_ch) {
        *next_s = *s;
        *next_ch = *activator;
        --next_ch->bag_count;
        if (waystone_bag_idx < next_ch->bag_count)
            memmove(&next_ch->bag[waystone_bag_idx], &next_ch->bag[waystone_bag_idx + 1],
                    (next_ch->bag_count - waystone_bag_idx) * sizeof next_ch->bag[0]);
        memset(&next_ch->bag[next_ch->bag_count], 0, sizeof next_ch->bag[0]);
        next_s->active_floor_depth = floor_tmp->floor_depth;
        next_s->current_floor = floor_tmp->floor_depth;
        next_s->waystone_mods = floor_tmp->waystone_mods;
        if (!next_s->is_ranked) {
            err = rvn_endless_session_commit_claim(save_root_opt, next_s, next_ch, 1);
        } else if (next_s->world_claim_seq == UINT64_MAX || next_ch->char_claim_seq == UINT64_MAX) {
            err = E(LIMIT);
        } else {
            ++next_s->world_claim_seq;
            ++next_ch->char_claim_seq;
            err = RVN_ENDLESS_OK;
        }
        if (err == RVN_ENDLESS_OK || err == E(COMMITTED_RECOVERY)) {
            (void)rvn_rng_next(rng);
            *s = *next_s;
            *activator = *next_ch;
            *out_floor = *floor_tmp;
        }
    }
    free(next_ch);
    free(next_s);
    free(floor_tmp);
    return err;
}
