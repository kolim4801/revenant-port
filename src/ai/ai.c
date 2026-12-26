/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ai/ai.h"
#include "fmt/def.h"
#include "sim/combat.h"
#include "sim/walkmap.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

const char *rvn_ai_component(void) { return "ai"; }

static int fold_ascii(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static int eq_ci(const char *a, const char *b)
{
    while (*a && fold_ascii((unsigned char)*a) == fold_ascii((unsigned char)*b)) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void hash_str(struct rvn_hash *h, const char *s)
{
    size_t n = strlen(s);
    rvn_hash_u32(h, (uint32_t)n);
    rvn_hash_bytes(h, s, n);
}

static int parse_i32(const char *s, int32_t *out)
{
    char *end;
    long long value = strtoll(s, &end, 0);
    if (end == s || *end || value < INT32_MIN || value > INT32_MAX)
        return -1;
    *out = (int32_t)value;
    return 0;
}

static int parse_int_list(const struct rvn_def *d, const struct rvn_def_node *row,
                          int32_t *const *dst, size_t min_n, size_t max_n,
                          size_t *out_n)
{
    size_t n = 0;
    for (uint32_t i = 1; i < row->tok_count; ++i) {
        const char *s = rvn_def_tok_text(d, row->first_tok + i);
        if (strcmp(s, ",") == 0)
            continue;
        if (n == max_n || parse_i32(s, dst[n]) != 0)
            return -1;
        ++n;
    }
    if (n < min_n)
        return -1;
    *out_n = n;
    return 0;
}

static void profile_hash(const struct rvn_ai_profile *p, struct rvn_hash *h)
{
    const int32_t values[] = {
        p->sight_min, p->sight_max, p->sight_range, p->sight_angle,
        p->hear_min, p->hear_max, p->hear_range, p->combat_range, p->max_attack_range,
        p->attack_freq_min, p->attack_freq_max, p->magic_freq_min, p->magic_freq_max,
        p->block_chance, p->block_min_ticks, p->block_max_ticks,
        p->retreat_at_pct, p->retreat_for_ticks
    };
    hash_str(h, p->name);
    for (size_t i = 0; i < sizeof values / sizeof values[0]; ++i)
        rvn_hash_u32(h, (uint32_t)values[i]);
    rvn_hash_u32(h, p->flags);
}

static int parse_char_block(const struct rvn_def *d, uint32_t blk, struct rvn_ai_profile *p)
{
    const struct rvn_def_node *block = &d->nodes[blk];
    const struct { const char *key; size_t min, max; int32_t *dst[4]; } rows[] = {
        {"SIGHT", 2, 4, {&p->sight_min, &p->sight_max, &p->sight_range, &p->sight_angle}},
        {"HEARING", 2, 3, {&p->hear_min, &p->hear_max, &p->hear_range}},
        {"COMBATRANGE", 1, 1, {&p->combat_range}},
        {"MAXATTACKRANGE", 1, 1, {&p->max_attack_range}},
        {"ATTACKFREQ", 1, 2, {&p->attack_freq_min, &p->attack_freq_max}},
        {"MAGICFREQ", 1, 2, {&p->magic_freq_min, &p->magic_freq_max}},
        {"BLOCK", 1, 3, {&p->block_chance, &p->block_min_ticks, &p->block_max_ticks}},
        {"RETREATAT", 1, 1, {&p->retreat_at_pct}},
        {"RETREATFOR", 1, 1, {&p->retreat_for_ticks}}
    };
    static const struct { const char *name; uint32_t bit; } flags[] = {
        {"INFRAVISION", RVN_AI_F_INFRAVISION}, {"LIGHTBLIND", RVN_AI_F_LIGHTBLIND},
        {"NOPARALYZE", RVN_AI_F_NOPARALYZE}, {"HAS_MAGIC", RVN_AI_F_HAS_MAGIC}
    };

    rvn_ai_profile_defaults(p);
    copy_str(p->name, sizeof p->name, rvn_def_tok_text(d, block->first_tok + 1));
    for (uint32_t i = block->first_child; i && i < d->node_count;
         i = d->nodes[i].next_sibling) {
        const struct rvn_def_node *row = &d->nodes[i];
        if (!row->tok_count)
            continue;
        const char *key = rvn_def_tok_text(d, row->first_tok);
        for (size_t j = 0; j < sizeof rows / sizeof rows[0]; ++j) {
            if (!eq_ci(key, rows[j].key))
                continue;
            size_t n;
            if (parse_int_list(d, row, rows[j].dst, rows[j].min, rows[j].max, &n) != 0)
                return -1;
            if (n == 1 && eq_ci(key, "ATTACKFREQ"))
                p->attack_freq_max = p->attack_freq_min;
            else if (n == 1 && eq_ci(key, "MAGICFREQ"))
                p->magic_freq_max = p->magic_freq_min;
            else if (n == 2 && eq_ci(key, "BLOCK"))
                p->block_max_ticks = p->block_min_ticks;
            break;
        }
        if (eq_ci(key, "NOPARALYZE"))
            p->flags |= RVN_AI_F_NOPARALYZE;
        else if (eq_ci(key, "MAGICATTACK"))
            p->flags |= RVN_AI_F_HAS_MAGIC;
        else if (eq_ci(key, "FLAGS"))
            for (uint32_t j = 1; j < row->tok_count; ++j) {
                const char *s = rvn_def_tok_text(d, row->first_tok + j);
                for (size_t k = 0; k < sizeof flags / sizeof flags[0]; ++k)
                    if (eq_ci(s, flags[k].name))
                        p->flags |= flags[k].bit;
            }
    }
    return 0;
}

void rvn_ai_profile_defaults(struct rvn_ai_profile *p)
{
    if (!p)
        return;
    *p = (struct rvn_ai_profile){
        .sight_min = 50, .sight_max = 100, .sight_range = 320, .sight_angle = 64,
        .hear_min = 50, .hear_max = 100, .hear_range = 240,
        .combat_range = 160, .max_attack_range = 64,
        .attack_freq_min = 10, .attack_freq_max = 30,
        .magic_freq_min = 40, .magic_freq_max = 120,
        .block_chance = 15, .block_min_ticks = 8, .block_max_ticks = 14,
        .retreat_at_pct = 0, .retreat_for_ticks = 60, .flags = 0
    };
}

void rvn_ai_profile_from_char_def(const struct rvn_char_def *def, struct rvn_ai_profile *out)
{
    rvn_ai_profile_defaults(out);
    if (!def || !out)
        return;

    memcpy(out->name, def->name, sizeof out->name - 1);
    out->sight_min = def->sight_min;
    out->sight_max = def->sight_max;
    out->sight_range = def->sight_range;
    out->sight_angle = def->sight_angle;
    out->hear_min = def->hear_min;
    out->hear_max = def->hear_max;
    out->hear_range = def->hear_range;
    out->combat_range = def->combat_range;
    out->max_attack_range = def->max_attack_range;
    out->attack_freq_min = def->attack_freq_min;
    out->attack_freq_max = def->attack_freq_max;
    out->magic_freq_min = def->magic_freq_min;
    out->magic_freq_max = def->magic_freq_max;
    out->block_chance = def->block_chance;
    out->block_min_ticks = def->block_min_ticks;
    out->block_max_ticks = def->block_max_ticks;
    if (def->retreat_at_hp > 0 && def->has_health && def->health > 0) {
        int64_t pct = ((int64_t)def->retreat_at_hp * 100 + def->health / 2) / def->health;
        out->retreat_at_pct = (int32_t)(pct < 1 ? 1 : pct > 100 ? 100 : pct);
    } else if (def->retreat_at_hp > 0) {
        out->retreat_at_pct = def->retreat_at_hp > 100 ? 100 : def->retreat_at_hp;
    } else {
        out->retreat_at_pct = 0;
    }
    out->retreat_for_ticks = def->retreat_for_ticks;
    if (def->flags & RVN_CHARF_INFRAVISION)
        out->flags |= RVN_AI_F_INFRAVISION;
    if (def->flags & RVN_CHARF_LIGHTBLIND)
        out->flags |= RVN_AI_F_LIGHTBLIND;
    if (def->no_paralyze)
        out->flags |= RVN_AI_F_NOPARALYZE;
    if (def->magic_freq_max > 0 || (def->has_mana && def->mana > 0))
        out->flags |= RVN_AI_F_HAS_MAGIC;
}

static int parse_def(const uint8_t *buf, size_t len, struct rvn_def *d)
{
    rvn_def_init(d);
    if (rvn_def_parse(buf, len, RVN_DEF_F_EOL_QUOTES | RVN_DEF_F_LINE_CONT, d) == RVN_DEF_OK &&
        d->node_count > 0)
        return 0;
    rvn_def_free(d);
    return -1;
}

static int is_character_block(const struct rvn_def *d, const struct rvn_def_node *node)
{
    return node->kind == RVN_DEF_NODE_BLOCK && node->tok_count >= 2 &&
           eq_ci(rvn_def_tok_text(d, node->first_tok), "CHARACTER");
}

int rvn_ai_profile_parse_char_def(const uint8_t *buf, size_t len,
                                 const char *char_name, struct rvn_ai_profile *out)
{
    struct rvn_def d;
    if (!buf || !out || len > RVN_DEF_MAX_BYTES || parse_def(buf, len, &d) != 0)
        return -1;

    uint32_t selected = 0, fallback = 0, count = 0;
    for (uint32_t i = d.nodes[0].first_child; i && i < d.node_count;
         i = d.nodes[i].next_sibling) {
        const struct rvn_def_node *node = &d.nodes[i];
        if (!is_character_block(&d, node))
            continue;
        const char *name = rvn_def_tok_text(&d, node->first_tok + 1);
        ++count;
        if (char_name ? eq_ci(name, char_name) : !eq_ci(name, "Default")) {
            selected = i;
            break;
        }
        fallback = i;
    }
    if (!selected && !char_name && count == 1)
        selected = fallback;

    struct rvn_ai_profile tmp;
    int result = selected ? parse_char_block(&d, selected, &tmp) : -1;
    rvn_def_free(&d);
    if (result == 0)
        *out = tmp;
    return result;
}

int rvn_ai_count_char_def_profiles(const uint8_t *buf, size_t len,
                                  uint32_t *out_count, uint64_t *out_hash)
{
    struct rvn_def d;
    if (!buf || !out_count || !out_hash || len > RVN_DEF_MAX_BYTES ||
        parse_def(buf, len, &d) != 0)
        return -1;

    struct rvn_hash h;
    rvn_hash_init(&h);
    uint32_t count = 0;
    for (uint32_t i = d.nodes[0].first_child; i && i < d.node_count;
         i = d.nodes[i].next_sibling) {
        if (!is_character_block(&d, &d.nodes[i]))
            continue;
        struct rvn_ai_profile p;
        if (parse_char_block(&d, i, &p) != 0) {
            rvn_def_free(&d);
            return -1;
        }
        profile_hash(&p, &h);
        ++count;
    }
    rvn_def_free(&d);
    *out_count = count;
    *out_hash = rvn_hash_digest(&h);
    return 0;
}

static int64_t clamp_i64(int64_t v, int64_t lo, int64_t hi)
{
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

static void facing_vec(uint8_t facing, int32_t *fx, int32_t *fy)
{
    static const int32_t directions[8][2] = {
        {0, -1}, {1, -1}, {1, 0}, {1, 1},
        {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}
    };
    *fx = directions[facing & 7u][0];
    *fy = directions[facing & 7u][1];
}

void rvn_ai_agent_init(struct rvn_ai_agent *a, const struct rvn_ai_profile *p,
                       int32_t x, int32_t y, int32_t z, int32_t max_hp)
{
    if (!a)
        return;
    *a = (struct rvn_ai_agent){0};
    if (p)
        a->profile = *p;
    else
        rvn_ai_profile_defaults(&a->profile);
    a->x = x;
    a->y = y;
    a->z = z;
    a->max_hp = max_hp > 0 ? max_hp : 1;
    a->hp = a->max_hp;
    a->state = RVN_AI_IDLE;
}

static int64_t abs_i64(int64_t v)
{
    return v < 0 ? -v : v;
}

static int64_t floor_div_cell(int64_t v)
{
    return v >= 0 ? v / RVN_WALK_CELL_SIZE :
        -((-v + RVN_WALK_CELL_SIZE - 1) / RVN_WALK_CELL_SIZE);
}

struct los_ray { int64_t x0, y0, z0, dx, dy, dz; };

static int cell_blocked(const struct rvn_walkmap *wm, const struct los_ray *ray,
                        int64_t cx, int64_t cy)
{
    const int64_t mx = cx * RVN_WALK_CELL_SIZE + RVN_WALK_CELL_SIZE / 2;
    const int64_t my = cy * RVN_WALK_CELL_SIZE + RVN_WALK_CELL_SIZE / 2;
    double t0 = 0.0, t1 = 1.0;
    if (ray->dx != 0) {
        double tx0 = ((double)(cx * RVN_WALK_CELL_SIZE) - (double)ray->x0) / (double)ray->dx;
        double tx1 = ((double)((cx + 1) * RVN_WALK_CELL_SIZE) - (double)ray->x0) / (double)ray->dx;
        if (tx0 > tx1) { double tmp = tx0; tx0 = tx1; tx1 = tmp; }
        if (tx0 > t0) t0 = tx0;
        if (tx1 < t1) t1 = tx1;
    }
    if (ray->dy != 0) {
        double ty0 = ((double)(cy * RVN_WALK_CELL_SIZE) - (double)ray->y0) / (double)ray->dy;
        double ty1 = ((double)((cy + 1) * RVN_WALK_CELL_SIZE) - (double)ray->y0) / (double)ray->dy;
        if (ty0 > ty1) { double tmp = ty0; ty0 = ty1; ty1 = tmp; }
        if (ty0 > t0) t0 = ty0;
        if (ty1 < t1) t1 = ty1;
    }
    if (t1 < t0) t0 = t1 = 0.5 * (t0 + t1);
    if (t0 < 0.0) t0 = 0.0;
    if (t1 > 1.0) t1 = 1.0;
    const double t_min = ray->dz >= 0 ? t0 : t1;
    const double ray_z = (double)ray->z0 + (double)ray->dz * t_min;
    const int16_t gz = rvn_walkmap_sample(wm, (int32_t)mx, (int32_t)my);
    return gz == RVN_WALK_VOID || gz == RVN_WALK_BLOCKED || (double)gz > ray_z;
}

int rvn_ai_has_walkmap_los(const struct rvn_walkmap *wm,
                           int32_t x0, int32_t y0, int32_t z0,
                           int32_t x1, int32_t y1, int32_t z1)
{
    if (!wm)
        return 1;

    const int64_t cx0 = floor_div_cell(x0), cy0 = floor_div_cell(y0);
    const int64_t cx1 = floor_div_cell(x1), cy1 = floor_div_cell(y1);
    const int64_t dx = (int64_t)x1 - x0, dy = (int64_t)y1 - y0, dz = (int64_t)z1 - z0;
    const struct los_ray ray = { x0, y0, z0, dx, dy, dz };
    if (cell_blocked(wm, &ray, cx0, cy0))
        return 0;
    if (cx0 == cx1 && cy0 == cy1)
        return !cell_blocked(wm, &ray, cx1, cy1);
    if (abs_i64(cx1 - cx0) + abs_i64(cy1 - cy0) > 256)
        return 0;

    const int64_t adx = abs_i64((int64_t)x1 - x0), ady = abs_i64((int64_t)y1 - y0);
    const int sx = (x1 > x0) - (x1 < x0), sy = (y1 > y0) - (y1 < y0);
    int64_t cx = cx0, cy = cy0;
    int64_t next_x = sx > 0 ? (cx0 + 1) * RVN_WALK_CELL_SIZE - x0 :
        (sx < 0 ? x0 - cx0 * RVN_WALK_CELL_SIZE : 0);
    int64_t next_y = sy > 0 ? (cy0 + 1) * RVN_WALK_CELL_SIZE - y0 :
        (sy < 0 ? y0 - cy0 * RVN_WALK_CELL_SIZE : 0);
    for (int i = 0; i < 512 && (cx != cx1 || cy != cy1); ++i) {
        const int can_x = cx != cx1;
        const int can_y = cy != cy1;
        const uint64_t tx = (uint64_t)next_x * (uint64_t)ady;
        const uint64_t ty = (uint64_t)next_y * (uint64_t)adx;
        if (!can_y || (can_x && tx < ty)) {
            cx += sx; next_x += RVN_WALK_CELL_SIZE;
        } else if (!can_x || ty < tx) {
            cy += sy; next_y += RVN_WALK_CELL_SIZE;
        } else {
            if (((cx + sx != cx1 || cy != cy1) && cell_blocked(wm, &ray, cx + sx, cy)) ||
                ((cx != cx1 || cy + sy != cy1) && cell_blocked(wm, &ray, cx, cy + sy)))
                return 0;
            cx += sx; cy += sy;
            next_x += RVN_WALK_CELL_SIZE; next_y += RVN_WALK_CELL_SIZE;
        }
        if ((cx != cx1 || cy != cy1) && cell_blocked(wm, &ray, cx, cy))
            return 0;
    }
    return !cell_blocked(wm, &ray, cx1, cy1);
}

/* Return the floored distance, or -1 outside the positive sense range. */
static int32_t retail_sense_distance(int64_t dx, int64_t dy, int64_t dz, int32_t range)
{
    if (range <= 0 || abs_i64(dx) > range || abs_i64(dy) > range || abs_i64(dz) > range)
        return -1;

    const uint64_t squared = (uint64_t)(dx * dx) + (uint64_t)(dy * dy) + (uint64_t)(dz * dz);
    const uint64_t limit = (uint64_t)range + 1;
    if (squared >= limit * limit)
        return -1;

    uint64_t dist = (uint64_t)sqrt((double)squared);
    /* Correct rounding when the squared distance is just below a perfect square. */
    if (dist * dist > squared)
        --dist;
    return (int32_t)dist;
}

static int64_t retail_sense_threshold(int32_t min, int32_t max, int32_t dist, int32_t range)
{
    return 100 - (max + ((int64_t)min - max) * dist / range);
}

static const double retail_angle_unit = 6.28318530717958647692 / 256.0;

static int retail_angle_delta(double ax, double ay, double bx, double by)
{
    const double cross = ax * by - ay * bx;
    const double dot = ax * bx + ay * by;
    const int delta = (int)round(atan2(cross, dot) / retail_angle_unit);
    return delta == 128 ? -128 : delta;
}

int rvn_ai_retail_can_see(const struct rvn_char_def *def,
                          int32_t ax, int32_t ay, int32_t az, uint8_t face_256,
                          int32_t tx, int32_t ty, int32_t tz,
                          int32_t target_light_vis, int target_invisible,
                          const struct rvn_walkmap *wm_opt)
{
    if (!def || target_invisible)
        return 0;

    const int64_t dx = (int64_t)tx - ax;
    const int64_t dy = (int64_t)ty - ay;
    const int32_t dist = retail_sense_distance(dx, dy, (int64_t)tz - az, def->sight_range);
    if (dist < 0)
        return 0;
    if (dist > 0 && def->sight_angle < 128) {
        int delta = 0;
        if (dx != 0 || dy != 0) {
            const double fx = sin(face_256 * retail_angle_unit);
            const double fy = -cos(face_256 * retail_angle_unit);
            delta = retail_angle_delta(fx, fy, (double)dx, (double)dy);
        }
        if (abs(delta) > def->sight_angle)
            return 0;
    }

    int64_t vis = target_light_vis;
    if (def->flags & RVN_CHARF_INFRAVISION)
        vis = 10000;
    else if (def->flags & RVN_CHARF_LIGHTBLIND)
        vis = 100 - vis;

    const int32_t eye_a = (int32_t)clamp_i64((int64_t)az + 50, INT32_MIN, INT32_MAX);
    const int32_t eye_t = (int32_t)clamp_i64((int64_t)tz + 50, INT32_MIN, INT32_MAX);
    if (!rvn_ai_has_walkmap_los(wm_opt, ax, ay, eye_a, tx, ty, eye_t))
        return 0;

    return vis >= retail_sense_threshold(def->sight_min, def->sight_max, dist,
                                          def->sight_range);
}

int rvn_ai_retail_can_hear(const struct rvn_char_def *def,
                           int32_t ax, int32_t ay, int32_t az,
                           int32_t tx, int32_t ty, int32_t tz,
                           int32_t target_noise, int target_invisible)
{
    if (!def || target_invisible)
        return 0;

    const int32_t dist = retail_sense_distance((int64_t)tx - ax, (int64_t)ty - ay,
                                               (int64_t)tz - az, def->hear_range);
    return dist >= 0 && target_noise > retail_sense_threshold(def->hear_min, def->hear_max,
                                                             dist, def->hear_range);
}

uint32_t rvn_ai_retail_freq_ticks(int32_t min_cs, int32_t max_cs, uint32_t sim_hz,
                                  struct rvn_rng *rng)
{
    const uint32_t lo = (uint32_t)clamp_i64((int64_t)min_cs * sim_hz / 100, 1, UINT32_MAX);
    const uint32_t hi = (uint32_t)clamp_i64((int64_t)max_cs * sim_hz / 100, lo, UINT32_MAX);
    if (rng && hi > lo)
        return lo + rvn_rng_below(rng, hi - lo + 1u);
    return lo;
}

int rvn_ai_flank_strafe_dir(int32_t ax, int32_t ay, int32_t tx, int32_t ty,
                            int32_t bx, int32_t by)
{
    if ((tx == ax && ty == ay) || (bx == ax && by == ay))
        return 0;
    const int delta = retail_angle_delta((double)((int64_t)tx - ax), (double)((int64_t)ty - ay),
                                         (double)((int64_t)bx - ax), (double)((int64_t)by - ay));
    if (delta > 32 && delta < 96)
        return -1;
    if (delta < -32 && delta > -96)
        return 1;
    return 0;
}

static int in_range_i64(int64_t dx, int64_t dy, int64_t dz, int64_t r)
{
    r = clamp_i64(r, 0, 1000000);
    return r > 0 && abs_i64(dx) <= r && abs_i64(dy) <= r &&
           abs_i64(dz) <= r && dx * dx + dy * dy + dz * dz <= r * r;
}

static int64_t sense_range(int32_t min_pct, int32_t max_pct, int32_t base_range,
                           int64_t env_pct, int32_t stealth)
{
    int64_t hi = clamp_i64(max_pct, 0, 200);
    int64_t lo = clamp_i64(min_pct, 0, hi);
    int64_t vis = clamp_i64(100 - (int64_t)stealth, 0, 100);
    int64_t sens = lo + (hi - lo) * vis / 100;
    int64_t eff = clamp_i64(base_range, 0, 1000000) * sens / 100 *
                  clamp_i64(env_pct, 0, 100) / 100;
    return clamp_i64(eff, 0, 1000000);
}

int rvn_ai_can_detect(const struct rvn_ai_agent *a, const struct rvn_ai_target *t)
{
    if (!a || !t || !t->is_alive || a->hp <= 0)
        return 0;

    int64_t dx = (int64_t)t->x - a->x;
    int64_t dy = (int64_t)t->y - a->y;
    if (abs_i64(dx) > 1000000 || abs_i64(dy) > 1000000)
        return 0;
    int64_t dz = (int64_t)t->z - a->z;
    if (abs_i64(dz) > 160)
        return 0;
    int64_t dist2_xy = dx * dx + dy * dy;
    int64_t dist2 = dist2_xy + dz * dz;

    int64_t hear_eff = sense_range(a->profile.hear_min, a->profile.hear_max,
                                   a->profile.hear_range, t->noise_level, t->stealth);
    if (hear_eff > 0 && dist2 <= hear_eff * hear_eff)
        return 1;
    if (!t->has_los)
        return 0;

    int64_t light_pct;
    if (a->profile.flags & RVN_AI_F_INFRAVISION)
        light_pct = 100;
    else if ((a->profile.flags & RVN_AI_F_LIGHTBLIND) && t->light_level >= 90)
        return 0;
    else if ((a->profile.flags & RVN_AI_F_LIGHTBLIND) && t->light_level >= 75)
        light_pct = 25;
    else
        light_pct = clamp_i64(t->light_level, 10, 100);

    int64_t sight_eff = sense_range(a->profile.sight_min, a->profile.sight_max,
                                    a->profile.sight_range, light_pct, t->stealth);
    if (sight_eff <= 0 || dist2 > sight_eff * sight_eff)
        return 0;

    static const uint16_t cos2_q10[65] = {
        1024, 1023, 1022, 1018, 1014, 1009, 1002, 994,
        985, 975, 964, 951, 938, 923, 908, 891,
        874, 856, 837, 817, 796, 775, 753, 731,
        708, 684, 661, 636, 612, 587, 562, 537,
        512, 487, 462, 437, 412, 388, 363, 340,
        316, 293, 271, 249, 228, 207, 187, 168,
        150, 133, 116, 101, 86, 73, 60, 49,
        39, 30, 22, 15, 10, 6, 2, 1, 0
    };
    int32_t k = a->profile.sight_angle;
    if (k > 0 && k < 128 && dist2_xy > 0) {
        int32_t fx, fy;
        facing_vec(a->facing, &fx, &fy);
        int64_t dot = dx * fx + dy * fy;
        int64_t f_len2 = (int64_t)fx * fx + (int64_t)fy * fy;
        if (k < 64) {
            if (dot <= 0 || dot * dot * 1024 < (int64_t)cos2_q10[k] * dist2_xy * f_len2)
                return 0;
        } else if (k == 64) {
            if (dot < 0)
                return 0;
        } else if (dot < 0 &&
                   dot * dot * 1024 > (int64_t)cos2_q10[128 - k] * dist2_xy * f_len2) {
            return 0;
        }
    }
    return 1;
}

void rvn_ai_hash(const struct rvn_ai_agent *a, struct rvn_hash *h)
{
    if (!h)
        return;
    if (!a) {
        rvn_hash_u32(h, 0);
        return;
    }

    profile_hash(&a->profile, h);
    rvn_hash_u32(h, (uint32_t)a->state);
    rvn_hash_u32(h, (uint32_t)a->x);
    rvn_hash_u32(h, (uint32_t)a->y);
    rvn_hash_u32(h, (uint32_t)a->z);
    rvn_hash_u32(h, a->facing);
    rvn_hash_u32(h, (uint32_t)a->hp);
    rvn_hash_u32(h, (uint32_t)a->max_hp);
    rvn_hash_u32(h, a->attack_cd);
    rvn_hash_u32(h, a->magic_cd);
    rvn_hash_u32(h, a->block_ticks);
    rvn_hash_u32(h, a->flee_ticks);
    rvn_hash_u32(h, a->alert_ticks);
    rvn_hash_u32(h, (uint32_t)a->last_seen_x);
    rvn_hash_u32(h, (uint32_t)a->last_seen_y);
    rvn_hash_u32(h, a->has_last_seen);
    uint32_t pn = a->patrol_count <= RVN_AI_MAX_PATROL ?
                  a->patrol_count : RVN_AI_MAX_PATROL;
    rvn_hash_u32(h, pn);
    rvn_hash_u32(h, a->patrol_index);
    for (uint32_t i = 0; i < pn; ++i) {
        rvn_hash_u32(h, (uint32_t)a->patrol[i].x);
        rvn_hash_u32(h, (uint32_t)a->patrol[i].y);
    }
}

uint64_t rvn_ai_digest(const struct rvn_ai_agent *a)
{
    struct rvn_hash h;
    rvn_hash_init(&h);
    rvn_ai_hash(a, &h);
    return rvn_hash_digest(&h);
}

static int32_t sign_i64(int64_t v)
{
    return (v > 0) - (v < 0);
}

static uint8_t vec_to_facing(int64_t dx, int64_t dy, uint8_t fallback)
{
    static const uint8_t directions[3][3] = {
        {7, 0, 1},
        {6, 0, 2},
        {5, 4, 3}
    };
    if (dx == 0 && dy == 0)
        return fallback & 7u;
    return directions[sign_i64(dy) + 1][sign_i64(dx) + 1];
}

static uint32_t rng_range_u32(struct rvn_rng *rng, int32_t lo, int32_t hi)
{
    if (lo < 0)
        lo = 0;
    if (hi < lo)
        hi = lo;
    uint64_t span = (uint64_t)(hi - lo) + 1u;
    if (!rng || span <= 1u)
        return (uint32_t)lo;
    if (span > UINT32_MAX)
        span = UINT32_MAX;
    return (uint32_t)lo + rvn_rng_below(rng, (uint32_t)span);
}

static void set_move(struct rvn_ai_agent *a, struct rvn_ai_decision *out,
                     int64_t dx, int64_t dy)
{
    out->move_dx = sign_i64(dx);
    out->move_dy = sign_i64(dy);
    out->desired_facing = vec_to_facing(dx, dy, a->facing);
    a->facing = out->desired_facing;
}

void rvn_ai_step(struct rvn_ai_agent *a, const struct rvn_ai_target *t_opt,
                 struct rvn_rng *rng, struct rvn_ai_decision *out)
{
    if (!a || !out)
        return;
    *out = (struct rvn_ai_decision){
        .action = RVN_AI_ACT_NONE,
        .desired_facing = a->facing & 7u
    };

    if (a->attack_cd)
        --a->attack_cd;
    if (a->magic_cd)
        --a->magic_cd;
    if (a->block_ticks)
        --a->block_ticks;
    if (a->flee_ticks)
        --a->flee_ticks;
    if (a->alert_ticks)
        --a->alert_ticks;
    if (a->alert_ticks == 0) a->has_last_seen = 0;

    if (a->hp <= 0) {
        a->state = RVN_AI_DEAD;
        return;
    }
    int detected = (t_opt && rvn_ai_can_detect(a, t_opt));
    if (detected) {
        a->last_seen_x = t_opt->x;
        a->last_seen_y = t_opt->y;
        a->has_last_seen = 1;
        a->alert_ticks = 90;
    }

    if (a->profile.retreat_at_pct > 0 && a->max_hp > 0 &&
        (int64_t)a->hp * 100 <= (int64_t)a->max_hp * a->profile.retreat_at_pct &&
        a->flee_ticks == 0 && detected) {
        a->block_ticks = 0;
        a->flee_ticks = a->profile.retreat_for_ticks > 0 ?
                        (uint32_t)a->profile.retreat_for_ticks : 60u;
    }
    if (a->flee_ticks > 0) {
        a->state = RVN_AI_FLEE;
        out->action = RVN_AI_ACT_FLEE;
        if (detected || a->has_last_seen) {
            int32_t tx = detected ? t_opt->x : a->last_seen_x;
            int32_t ty = detected ? t_opt->y : a->last_seen_y;
            set_move(a, out, (int64_t)a->x - tx, (int64_t)a->y - ty);
        }
        return;
    }

    int64_t dz = t_opt ? (int64_t)t_opt->z - a->z : 0;
    int can_attack = t_opt && t_opt->is_alive && t_opt->has_los &&
                     abs_i64(dz) <= 48;

    if (detected) {
        int64_t dx = (int64_t)t_opt->x - a->x;
        int64_t dy = (int64_t)t_opt->y - a->y;
        a->facing = vec_to_facing(dx, dy, a->facing);
        out->desired_facing = a->facing;

        int64_t max_atk = a->profile.max_attack_range > 0 ?
                          a->profile.max_attack_range : 64;
        int64_t magic_range = a->profile.combat_range > 0 ?
                              a->profile.combat_range : a->profile.sight_range;
        int can_melee = can_attack && in_range_i64(dx, dy, dz, max_atk);
        if (!can_melee)
            a->block_ticks = 0;
        if (can_melee) {
            if (a->block_ticks > 0) {
                a->state = RVN_AI_BLOCK;
                out->action = RVN_AI_ACT_BLOCK;
            } else if (t_opt->is_attacking && a->profile.block_chance > 0 && rng &&
                       rvn_rng_below(rng, 100u) < (uint32_t)a->profile.block_chance) {
                uint32_t bt = rng_range_u32(rng, a->profile.block_min_ticks,
                                            a->profile.block_max_ticks);
                a->block_ticks = bt ? bt : 1u;
                a->state = RVN_AI_BLOCK;
                out->action = RVN_AI_ACT_BLOCK;
            } else if (a->attack_cd == 0) {
                uint32_t cd = rng_range_u32(rng, a->profile.attack_freq_min,
                                            a->profile.attack_freq_max);
                a->attack_cd = cd ? cd : 1u;
                a->state = RVN_AI_MELEE;
                out->action = RVN_AI_ACT_MELEE;
            } else {
                a->state = RVN_AI_PURSUE;
            }
        } else if (can_attack && (a->profile.flags & RVN_AI_F_HAS_MAGIC) &&
                   a->magic_cd == 0 && in_range_i64(dx, dy, dz, magic_range)) {
            uint32_t cd = rng_range_u32(rng, a->profile.magic_freq_min,
                                        a->profile.magic_freq_max);
            a->magic_cd = cd ? cd : 1u;
            a->state = RVN_AI_MAGIC;
            out->action = RVN_AI_ACT_MAGIC;
        } else {
            a->state = RVN_AI_PURSUE;
            out->action = RVN_AI_ACT_MOVE;
            set_move(a, out, dx, dy);
        }
        return;
    }

    a->block_ticks = 0;
    if (a->has_last_seen && a->alert_ticks > 0) {
        int64_t dx = (int64_t)a->last_seen_x - a->x;
        int64_t dy = (int64_t)a->last_seen_y - a->y;
        if (dx == 0 && dy == 0) {
            a->has_last_seen = 0;
        } else {
            a->state = RVN_AI_ALERT;
            out->action = RVN_AI_ACT_MOVE;
            set_move(a, out, dx, dy);
            return;
        }
    }

    if (a->patrol_count > 0) {
        uint8_t pc = a->patrol_count <= RVN_AI_MAX_PATROL ?
                     a->patrol_count : RVN_AI_MAX_PATROL;
        if (a->patrol_index >= pc)
            a->patrol_index = 0;
        int64_t dx = (int64_t)a->patrol[a->patrol_index].x - a->x;
        int64_t dy = (int64_t)a->patrol[a->patrol_index].y - a->y;
        if (abs_i64(dx) <= 4 && abs_i64(dy) <= 4) {
            a->patrol_index = (uint8_t)((a->patrol_index + 1u) % pc);
            dx = (int64_t)a->patrol[a->patrol_index].x - a->x;
            dy = (int64_t)a->patrol[a->patrol_index].y - a->y;
        }
        a->state = RVN_AI_PATROL;
        out->action = RVN_AI_ACT_MOVE;
        set_move(a, out, dx, dy);
        return;
    }

    a->state = RVN_AI_IDLE;
    out->action = RVN_AI_ACT_NONE;
}
