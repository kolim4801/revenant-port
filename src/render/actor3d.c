/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "render/actor3d.h"
#include "vfs/vfs.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define ACTOR3D_MODELS 64u
#define ACTOR3D_PI 3.14159265358979323846f

struct actor3d_model {
    char path[256];
    struct rvn_cgsr c;
    struct rvn_cgsr_i3d_info info;
    struct rvn_cgsr_i3d_tex_bank tex;
    uint64_t weapon_obj_mask;
    uint32_t weapon_bone_idx;
    uint8_t has_weapon_bone;
    uint32_t w, h;
    int32_t regx, regy;
};

struct rvn_actor3d_cache {
    const struct rvn_vfs *vfs;
    struct actor3d_model models[ACTOR3D_MODELS];
    uint32_t count, bone_cap;
    struct rvn_cgsr_i3d_trs *bones, *prev;
    float *depth;
    size_t depth_cap;
    uint8_t *ss_rgba;
    float *ss_zbuf;
    int8_t *ss_norm;
    size_t ss_cap, ss_gbuf_cap;
    uint8_t shadow[44u * 22u * 4u];
};

static unsigned char lower(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static void copy_text(char *dst, size_t cap, const char *src)
{
    size_t n = 0;
    if (src) while (n + 1 < cap && src[n]) { dst[n] = src[n]; ++n; }
    dst[n] = 0;
}

static int folded_path(const char *src, char dst[256])
{
    size_t n = 0;
    if (!src) return 0;
    while (*src && *src != '#') {
        if (n == 255) return 0;
        unsigned char ch = lower((unsigned char)*src++);
        dst[n++] = ch == '\\' ? '/' : (char)ch;
    }
    dst[n] = 0;
    return n != 0;
}

static int equal(const char *a, const char *b)
{
    while (*a && *b && lower((unsigned char)*a) == lower((unsigned char)*b)) {
        ++a; ++b;
    }
    return *a == *b;
}

static void clear_models(struct rvn_actor3d_cache *cache)
{
    for (uint32_t i = 0; i < cache->count; ++i) {
        rvn_cgsr_free(&cache->models[i].c);
        rvn_cgsr_i3d_tex_bank_free(&cache->models[i].tex);
    }
    memset(cache->models, 0, sizeof cache->models);
    cache->count = 0;
}

struct rvn_actor3d_cache *rvn_actor3d_cache_create(const struct rvn_vfs *vfs)
{
    struct rvn_actor3d_cache *cache = calloc(1, sizeof *cache);
    if (!cache) return NULL;
    cache->vfs = vfs;
    for (unsigned y = 0; y < 22; ++y) for (unsigned x = 0; x < 44; ++x) {
        float dx = ((float)x + 0.5f - 22.0f) / 22.0f;
        float dy = ((float)y + 0.5f - 11.0f) / 11.0f;
        float r2 = dx*dx + dy*dy;
        float outer = fmaxf(0.0f, 1.0f - r2);
        float core = fmaxf(0.0f, 1.0f - (dx*dx / 0.36f + dy*dy / 0.42f));
        float a = fminf(240.0f, 150.0f * outer * outer + 95.0f * core * core);
        cache->shadow[((size_t)y * 44u + x) * 4u + 3u] =
            (uint8_t)a;
    }
    return cache;
}

void rvn_actor3d_cache_destroy(struct rvn_actor3d_cache *cache)
{
    if (!cache) return;
    clear_models(cache);
    free(cache->bones); free(cache->prev); free(cache->depth);
    free(cache->ss_rgba); free(cache->ss_zbuf); free(cache->ss_norm);
    free(cache);
}

void rvn_actor3d_cache_set_vfs(struct rvn_actor3d_cache *cache, const struct rvn_vfs *vfs)
{
    if (!cache) return;
    /* Also permits invalidating a VFS whose mounts changed in place. */
    clear_models(cache);
    cache->vfs = vfs;
}

void rvn_actor3d_slot_free(struct rvn_actor3d_slot *slot)
{
    if (!slot) return;
    free(slot->rgba);
    free(slot->depth);
    free(slot->normals);
    free(slot->shadow_rgba);
    memset(slot, 0, sizeof *slot);
}

static struct actor3d_model *get_model(struct rvn_actor3d_cache *cache, const char *path)
{
    char folded[256];
    if (!cache || !cache->vfs || !folded_path(path, folded)) return NULL;
    char prefixed[sizeof folded] = {0};
    size_t n = strlen(folded);
    if (strncmp(folded, "imagery/", 8) && n + 8 < sizeof prefixed) {
        memcpy(prefixed, "imagery/", 8);
        memcpy(prefixed + 8, folded, n + 1);
    }
    for (uint32_t i = 0; i < cache->count; ++i)
        if (!strcmp(cache->models[i].path, folded) ||
            (prefixed[0] && !strcmp(cache->models[i].path, prefixed))) return &cache->models[i];
    if (cache->count == ACTOR3D_MODELS) return NULL;
    uint8_t *raw = NULL;
    size_t len = 0;
    if (rvn_vfs_read(cache->vfs, folded, RVN_CGSR_MAX_BYTES, &raw, &len) != RVN_VFS_OK) {
        if (!prefixed[0] ||
            rvn_vfs_read(cache->vfs, prefixed, RVN_CGSR_MAX_BYTES, &raw, &len) != RVN_VFS_OK)
            return NULL;
        memcpy(folded, prefixed, strlen(prefixed) + 1);
    }
    struct actor3d_model *m = &cache->models[cache->count];
    enum rvn_cgsr_err err = rvn_cgsr_parse(raw, len, &m->c);
    free(raw);
    if (err != RVN_CGSR_OK || m->c.kind != RVN_CGSR_KIND_MODEL3D ||
        rvn_cgsr_i3d_inspect(&m->c, &m->info) != RVN_CGSR_OK || !m->info.bone_count ||
        rvn_cgsr_i3d_tex_bank_decode(&m->c, &m->tex) != RVN_CGSR_OK) {
        rvn_cgsr_free(&m->c);
        rvn_cgsr_i3d_tex_bank_free(&m->tex);
        memset(m, 0, sizeof *m);
        return NULL;
    }
    /* Reserve symmetric room for rotation, limbs and root motion at fixed scale.
       Reject extreme models rather than shrink them or overflow the canvas. */
    float x = fmaxf(fabsf((float)m->info.min_x_q16), fabsf((float)m->info.max_x_q16)) / 65536.0f;
    float y = fmaxf(fabsf((float)m->info.min_y_q16), fabsf((float)m->info.max_y_q16)) / 65536.0f;
    float z = fmaxf(fabsf((float)m->info.min_z_q16), fabsf((float)m->info.max_z_q16)) / 65536.0f;
    float radius = sqrtf(x*x + y*y + z*z);
    float side = ceilf(fmaxf(192.0f, radius * 3.2f + 64.0f));
    if (!isfinite(side) || side > RVN_CGSR_MAX_DIM) {
        rvn_cgsr_free(&m->c); rvn_cgsr_i3d_tex_bank_free(&m->tex);
        memset(m, 0, sizeof *m);
        return NULL;
    }
    m->weapon_obj_mask = rvn_cgsr_i3d_object_mask(&m->c, "sword");
    m->has_weapon_bone = (uint8_t)(rvn_cgsr_i3d_find_object(&m->c, "sword", &m->weapon_bone_idx) != 0);
    m->w = m->h = (uint32_t)side;
    m->regx = (int32_t)(m->w / 2u);
    m->regy = (int32_t)((m->h * 3u) / 4u);
    copy_text(m->path, sizeof m->path, folded);
    ++cache->count;
    return m;
}

int rvn_actor3d_has_model(struct rvn_actor3d_cache *cache, const char *imagery_path)
{
    return get_model(cache, imagery_path) != NULL;
}

int rvn_actor3d_prewarm(struct rvn_actor3d_cache *cache, const char *model_path)
{
    return get_model(cache, model_path) != NULL;
}

uint32_t rvn_actor3d_resolve_state(const struct rvn_cgsr *c, const char *req_state,
                                 int *out_loop)
{
    static const char *const names[][10] = {
        {"stand", "idle", "walk", "combat", "taunt", "bark", "say", "0", NULL},
        {"combat_stand", "combat", "stand", "idle", "walk", "0", NULL},
        {"walk", "walkf", "combatf", "runf", "combatrunf", "leftwalk", "rightwalk", "walk", NULL},
        {"combat_walk", "combatf", "combatrunf", "walkf", "runf", "leftwalk", "rightwalk", "combat", NULL},
        {"run", "runf", "combatrunf", "walkf", "combatf", NULL},
        {"combat_run", "combatrunf", "runf", "combatf", "walkf", NULL},
        {"attack", "swing", "chop", "thrust", "bite", "punch", NULL},
        {"swing", "chop", "thrust", "upslash", "swingaxe", "smash", "bite", "jumpbite", "punch", NULL},
        {"chop", "swingaxe", "smash", "swing", NULL},
        {"thrust", "bite", "swing", NULL},
        {"spell", "bsay", "say", "bark", "taunt", "swing", NULL},
        {"block", "cblock", "block", "combat", NULL},
        {"dead", "combat to cdead", "death", "dead", "cdead", "die", NULL}
    };
    const char *req = rvn_cgsr_state_base_name(req_state ? req_state : "stand", NULL);
    unsigned row = 0;
    int known = 0;
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i)
        if (equal(req, names[i][0])) { row = i; known = 1; break; }
    const int one_shot_custom = equal(req, "resurrect") || equal(req, "impact") ||
        equal(req, "pickup") || equal(req, "invoke1") || equal(req, "invoke2");
    if (out_loop) *out_loop = !(one_shot_custom || (known && ((row >= 6u && row <= 10u) || row == 12u)));
    uint32_t state;
    if (!known && rvn_cgsr_find_state(c, req, &state)) return state;
    /* Skip synthetic row keys so walk resolves to walkf/combatf, never 100:walk idle. */
    unsigned first = (row >= 1u && row <= 6u) || row == 11u || row == 12u ? 1u : 0u;
    for (unsigned i = first; names[row][i]; ++i)
        if (rvn_cgsr_find_state(c, names[row][i], &state)) return state;
    return 0;
}

static int is_locomotion_req(const char *req)
{
    const char *name = rvn_cgsr_state_base_name(req ? req : "stand", NULL);
    return equal(name, "walk") || equal(name, "combat_walk") ||
           equal(name, "run") || equal(name, "combat_run");
}

static uint32_t animation_period(const struct actor3d_model *m, uint32_t state, int loop)
{
    uint32_t n = state < m->c.state_count ? m->c.states[state].anim_frames : 1u;
    if (n < 1u) n = 1u;
    return loop && n >= 3u && rvn_cgsr_i3d_state_closes_loop(&m->c, state) ? n - 1u : n;
}

static float interp_frame(const struct actor3d_model *m, uint32_t state,
                          float a, float b, int loop, float alpha)
{
    if (alpha >= 1.0f) return b;
    if (alpha <= 0.0f) return a;
    if (!loop) return a + (b - a) * alpha;
    float period = (float)animation_period(m, state, loop);
    if (period <= 1.0f) return 0.0f;
    float delta = fmodf(b - a, period);
    if (delta > period * 0.5f) delta -= period;
    if (delta < -period * 0.5f) delta += period;
    float frame = fmodf(a + delta * alpha, period);
    if (frame < 0.0f) frame += period;
    return frame < period ? frame : 0.0f;
}

static float advance_frame(const struct actor3d_model *m, uint32_t state,
                           float frame, float dt, int loop)
{
    uint32_t n = animation_period(m, state, loop);
    if (n <= 1) return 0;
    if (loop) return fmodf(frame + fmodf(dt, (float)n), (float)n);
    return fminf((float)(n - 1u), frame + dt);
}

void rvn_actor3d_slot_step(struct rvn_actor3d_cache *cache,
    struct rvn_actor3d_slot *slot, const char *model_path, const char *req_state,
    uint8_t target_facing, float dt_frames)
{
    rvn_actor3d_slot_step_yaw(cache, slot, model_path, req_state,
        (float)(target_facing & 7u) * (ACTOR3D_PI / 4.0f), dt_frames);
}

static float wrap_2pi(float a)
{
    if (!isfinite(a)) return 0;
    a = fmodf(a, 2.0f * ACTOR3D_PI);
    if (a < 0) a += 2.0f * ACTOR3D_PI;
    return a < 2.0f * ACTOR3D_PI ? a : 0;
}

static float shortest_arc_delta(float from, float to)
{
    const float turn = 2.0f * ACTOR3D_PI;
    float delta = to - from;
    if (fabsf(delta) >= turn) delta = fmodf(delta, turn);
    if (delta > ACTOR3D_PI) delta -= turn;
    if (delta < -ACTOR3D_PI) delta += turn;
    return delta;
}

static void step_yaw(struct rvn_actor3d_slot *slot, float target, float dt)
{
    /* Fixed half-frame steps give identical turns at 30 and 60 Hz. The speed
       cap and velocity lag settle a quarter turn within seven reference frames. */
    while (dt > 0) {
        float h = fminf(dt, 0.5f);
        float delta = shortest_arc_delta(slot->cur_yaw, target);
        if (fabsf(delta) < 0.003f && fabsf(slot->yaw_vel) < 0.005f) {
            slot->cur_yaw = target;
            slot->yaw_vel = 0;
            break;
        }
        float desired_v = fminf(0.32f, fmaxf(-0.32f, delta * 0.90f));
        slot->yaw_vel += (desired_v - slot->yaw_vel) * (1.0f - expf(-3.0f * h));
        float step = slot->yaw_vel * h;
        if ((delta >= 0 && step >= delta) || (delta <= 0 && step <= delta)) {
            step = delta;
            slot->yaw_vel = 0;
        }
        slot->cur_yaw = wrap_2pi(slot->cur_yaw + step);
        dt -= h;
    }
}

static void snapshot_slot(struct rvn_actor3d_slot *slot)
{
    slot->snap_cur_state = slot->cur_state;
    slot->snap_prev_state = slot->prev_state;
    slot->snap_anim_frame = slot->anim_frame;
    slot->snap_prev_frame = slot->prev_frame;
    slot->snap_blend_alpha = slot->blend_alpha;
    slot->snap_cur_yaw = slot->cur_yaw;
    slot->snap_cur_loop = slot->cur_loop;
    slot->snap_prev_loop = slot->prev_loop;
}

void rvn_actor3d_slot_step_yaw(struct rvn_actor3d_cache *cache,
    struct rvn_actor3d_slot *slot, const char *model_path, const char *req_state,
    float target_yaw_rad, float dt_frames)
{
    if (!slot) return;
    struct actor3d_model *m = get_model(cache, model_path);
    if (!m) return;
    int loop;
    uint32_t state = rvn_actor3d_resolve_state(&m->c, req_state, &loop);
    float target = wrap_2pi(target_yaw_rad);
    int snap_reset = 0;
    if (!slot->inited || strcmp(slot->model_path, m->path)) {
        snap_reset = 1;
        rvn_actor3d_slot_free(slot);
        slot->cur_state = slot->prev_state = state;
        slot->cur_loop = slot->prev_loop = loop;
        slot->cur_yaw = target;
        slot->yaw_vel = 0;
        slot->blend_alpha = 1;
        slot->inited = 1;
        copy_text(slot->model_path, sizeof slot->model_path, m->path);
    } else if (slot->cur_state != state) {
        snap_reset = 1;
        float next_frame = 0;
        if (is_locomotion_req(slot->last_req) && is_locomotion_req(req_state)) {
            float old_period = (float)animation_period(m, slot->cur_state, slot->cur_loop);
            float new_period = (float)animation_period(m, state, loop);
            next_frame = fmodf((slot->anim_frame / old_period) * new_period, new_period);
            if (next_frame < 0) next_frame += new_period;
        }
        slot->prev_state = slot->cur_state;
        slot->prev_frame = slot->anim_frame;
        slot->prev_loop = slot->cur_loop;
        slot->cur_state = state;
        slot->cur_loop = loop;
        slot->anim_frame = next_frame;
        slot->blend_alpha = 0;
    }
    if (!snap_reset) snapshot_slot(slot);
    slot->cur_loop = loop;
    copy_text(slot->last_req, sizeof slot->last_req, req_state ? req_state : "stand");
    slot->target_yaw = target;
    float dt = isfinite(dt_frames) ? fminf(30.0f, fmaxf(0, dt_frames)) : 0;
    step_yaw(slot, target, dt);
    slot->anim_frame = advance_frame(m, state, slot->anim_frame, dt, loop);
    slot->prev_frame = advance_frame(m, slot->prev_state, slot->prev_frame, dt, slot->prev_loop);
    slot->blend_alpha = fminf(1, slot->blend_alpha + 0.20f * dt);
    if (snap_reset) snapshot_slot(slot);
}

static int scratch(struct rvn_actor3d_cache *cache, uint32_t count, int32_t w, int32_t h)
{
    if (w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / (size_t)h / sizeof(float) ||
        (size_t)w > SIZE_MAX / (size_t)h / 4u) return 0;
    if (count > cache->bone_cap) {
        if (SIZE_MAX / count < sizeof *cache->bones) return 0;
        struct rvn_cgsr_i3d_trs *a = malloc((size_t)count * sizeof *a);
        struct rvn_cgsr_i3d_trs *b = malloc((size_t)count * sizeof *b);
        if (!a || !b) { free(a); free(b); return 0; }
        free(cache->bones); free(cache->prev);
        cache->bones = a; cache->prev = b; cache->bone_cap = count;
    }
    size_t pixels = (size_t)w * h;
    if (pixels > cache->depth_cap) {
        float *depth = realloc(cache->depth, pixels * sizeof *depth);
        if (!depth) return 0;
        cache->depth = depth; cache->depth_cap = pixels;
    }
    return 1;
}

static int ss_dims_fit(int32_t w, int32_t h)
{
    return w > 0 && h > 0 && (uint32_t)w <= RVN_CGSR_MAX_DIM / 2u &&
        (uint32_t)h <= RVN_CGSR_MAX_DIM / 2u;
}

static int ensure_ss_scratch(struct rvn_actor3d_cache *cache,
    uint32_t bone_count, int32_t w, int32_t h, int need_gbuf)
{
    if (!ss_dims_fit(w, h)) return 0;
    const int32_t sw = w * 2, sh = h * 2;
    if (!scratch(cache, bone_count, sw, sh)) return 0;
    const size_t pixels = (size_t)sw * (size_t)sh;
    if (pixels > cache->ss_cap) {
        uint8_t *rgba = realloc(cache->ss_rgba, pixels * 4u);
        if (!rgba) return 0;
        cache->ss_rgba = rgba;
        cache->ss_cap = pixels;
    }
    if (need_gbuf && pixels > cache->ss_gbuf_cap) {
        float *zbuf = realloc(cache->ss_zbuf, pixels * sizeof *zbuf);
        if (!zbuf) return 0;
        cache->ss_zbuf = zbuf;
        int8_t *norm = realloc(cache->ss_norm, pixels * 3u);
        if (!norm) return 0;
        cache->ss_norm = norm;
        cache->ss_gbuf_cap = pixels;
    }
    return 1;
}

static void resolve_ss(const struct rvn_actor3d_cache *cache, size_t w, size_t h,
    uint8_t *rgba, float *depth, int8_t *normals)
{
    static const uint8_t coverage_alpha[] = {0, 64, 128, 191, 255};
    const size_t sw = w * 2u;
    for (size_t y = 0; y < h; ++y) {
        for (size_t x = 0; x < w; ++x) {
            const size_t base = 2u * y * sw + 2u * x;
            const size_t samples[] = {base, base + 1u, base + sw, base + sw + 1u};
            unsigned cov = 0, rgb[3] = {0};
            int normal[3] = {0};
            float min_depth = INFINITY;
            for (unsigned i = 0; i < 4u; ++i) {
                const size_t at = samples[i];
                const uint8_t *s = cache->ss_rgba + at * 4u;
                if (!s[3]) continue;
                ++cov;
                for (unsigned k = 0; k < 3u; ++k) rgb[k] += s[k];
                if (depth && cache->ss_zbuf[at] < min_depth)
                    min_depth = cache->ss_zbuf[at];
                if (normals) {
                    for (unsigned k = 0; k < 3u; ++k)
                        normal[k] += cache->ss_norm[at * 3u + k];
                }
            }
            const size_t at = y * w + x;
            if (!cov) {
                memset(rgba + at * 4u, 0, 4u);
                if (depth) depth[at] = FLT_MAX;
                if (normals) memset(normals + at * 3u, 0, 3u);
                continue;
            }
            for (unsigned k = 0; k < 3u; ++k)
                rgba[at * 4u + k] = (uint8_t)((rgb[k] + cov / 2u) / cov);
            rgba[at * 4u + 3u] = coverage_alpha[cov];
            /* The rasterizer exports -z * scale. Restore the 1x depth units. */
            if (depth) depth[at] = min_depth * 0.5f;
            if (normals) {
                const int length_sq = normal[0]*normal[0] + normal[1]*normal[1] +
                                      normal[2]*normal[2];
                const float scale = length_sq ? 127.0f / sqrtf((float)length_sq) : 0.0f;
                for (unsigned k = 0; k < 3u; ++k)
                    normals[at * 3u + k] = (int8_t)lroundf(
                        fminf(127.0f, fmaxf(-127.0f, (float)normal[k] * scale)));
            }
        }
    }
}

static int row_has_alpha(const struct rvn_actor3d_slot *slot, uint32_t y)
{
    const uint8_t *row = slot->rgba + (size_t)y * slot->w * 4u;
    for (uint32_t x = 0; x < slot->w; ++x)
        if (row[(size_t)x * 4u + 3u] != 0) return 1;
    return 0;
}

static void apply_armor_tint(uint8_t *rgba, uint32_t w, uint32_t h,
    uint8_t tr, uint8_t tg, uint8_t tb)
{
    for (uint32_t y = (uint32_t)((uint64_t)h * 22u / 100u);
         y < (uint32_t)((uint64_t)h * 84u / 100u); ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t *p = rgba + ((size_t)y * w + x) * 4u;
            if (p[3] < 128 || (p[0] > p[1] + 18 && p[1] > p[2] + 12 && p[0] > 120))
                continue;
            p[0] = (uint8_t)((p[0] * 65u + tr * 35u) / 100u);
            p[1] = (uint8_t)((p[1] * 65u + tg * 35u) / 100u);
            p[2] = (uint8_t)((p[2] * 65u + tb * 35u) / 100u);
        }
    }
}

struct prepared_weapon {
    struct actor3d_model *wm;
    struct rvn_cgsr_i3d_trs stack_bones[32];
    struct rvn_cgsr_i3d_trs *bones;
    uint32_t count;
    float attach_mat[16];
};

static void prepared_weapon_free(struct prepared_weapon *pw)
{
    if (pw->bones != pw->stack_bones) free(pw->bones);
    pw->bones = NULL;
}

static int prepare_weapon_attach(struct prepared_weapon *pw,
    struct rvn_actor3d_cache *cache, const char *equip_weapon_path,
    const struct actor3d_model *m, const struct rvn_cgsr_i3d_trs *actor_bones,
    uint32_t actor_bone_count)
{
    if (!equip_weapon_path || !*equip_weapon_path ||
        !(pw->wm = get_model(cache, equip_weapon_path)) || !pw->wm->info.bone_count ||
        !m->has_weapon_bone || m->weapon_bone_idx >= actor_bone_count ||
        !rvn_cgsr_i3d_bone_matrix(actor_bones, actor_bone_count, m->weapon_bone_idx, pw->attach_mat))
        return 0;
    const uint32_t cap = pw->wm->info.bone_count;
    if (SIZE_MAX / cap < sizeof *pw->bones) return 0;
    pw->bones = cap <= 32u ? pw->stack_bones : malloc((size_t)cap * sizeof *pw->bones);
    if (!pw->bones) return 0;
    int loop;
    uint32_t state = rvn_actor3d_resolve_state(&pw->wm->c, NULL, &loop);
    return rvn_cgsr_i3d_eval_trs(&pw->wm->c, state, 0.0f, loop,
        pw->bones, cap, &pw->count) == RVN_CGSR_OK;
}

static void build_pose_shadow(struct rvn_actor3d_slot *slot)
{
    enum { SW = 64u, SH = 36u, SREGX = 28, SREGY = 20 };
    if (!slot->shadow_rgba) {
        slot->shadow_rgba = calloc(SW * SH * 4u, 1u);
        if (!slot->shadow_rgba) return;
    }
    slot->shadow_w = SW;
    slot->shadow_h = SH;
    slot->shadow_regx = SREGX;
    slot->shadow_regy = SREGY;

    uint8_t raw[64u * 36u] = {0};
    for (uint32_t y = 0; y < SH; ++y) {
        for (uint32_t x = 0; x < SW; ++x) {
            float dx = ((float)x + 0.5f - (float)SREGX) / 16.0f;
            float dy = ((float)y + 0.5f - (float)SREGY) / 9.0f;
            float core = fmaxf(0.0f, 1.0f - (dx * dx + dy * dy));
            raw[y * SW + x] = (uint8_t)(120.0f * core * core);
        }
    }

    for (uint32_t y = 0; y < slot->h; ++y) {
        int32_t dy = slot->regy - (int32_t)y;
        if (dy < -6) continue;
        const uint8_t *row = slot->rgba + (size_t)y * slot->w * 4u;
        for (uint32_t x = 0; x < slot->w; ++x) {
            if (row[(size_t)x * 4u + 3u] < 96u) continue;
            int32_t dx = (int32_t)x - slot->regx;
            int32_t sx = SREGX + (dx * 3) / 4 + (dy * 11) / 32;
            int32_t sy = SREGY - (dy * 5) / 24 + (dx / 10);
            if (sx >= 0 && sx < (int32_t)SW && sy >= 0 && sy < (int32_t)SH) {
                int32_t val = 195 - (dy > 0 ? dy * 3 / 2 : 0);
                if (val < 60) val = 60;
                if (val > 195) val = 195;
                if (val > raw[sy * SW + sx]) raw[sy * SW + sx] = (uint8_t)val;
            }
        }
    }

    uint8_t tmp[SW * SH];
    for (uint32_t y = 0; y < SH; ++y) {
        const uint8_t *row = raw + y * SW;
        for (uint32_t x = 0; x < SW; ++x) {
            uint32_t left = x > 0 ? x - 1u : x;
            uint32_t right = x + 1u < SW ? x + 1u : x;
            tmp[y * SW + x] = (uint8_t)((row[left] + 2u * row[x] + row[right]) / 4u);
        }
    }
    for (uint32_t y = 0; y < SH; ++y) {
        uint32_t above = y > 0 ? y - 1u : y;
        uint32_t below = y + 1u < SH ? y + 1u : y;
        for (uint32_t x = 0; x < SW; ++x) {
            uint32_t at = y * SW + x;
            uint32_t alpha = (tmp[above * SW + x] + 2u * tmp[at] + tmp[below * SW + x]) / 4u;
            uint8_t *pixel = slot->shadow_rgba + at * 4u;
            pixel[0] = pixel[1] = pixel[2] = 0;
            pixel[3] = (uint8_t)(alpha > 215u ? 215u : alpha);
        }
    }
}

static int slot_render_impl(struct rvn_actor3d_cache *cache,
    struct rvn_actor3d_slot *slot, const char *model_path,
    int32_t world_x, int32_t world_y, int32_t world_z,
    uint8_t class_id, uint8_t flags, float alpha, int crop_y,
    struct rvn_world_sprite *out_sprite)
{
    if (!slot || !out_sprite) return 0;
    memset(out_sprite, 0, sizeof *out_sprite);
    struct actor3d_model *m = get_model(cache, model_path);
    if (!m) return 0;
    if (!slot->inited || strcmp(slot->model_path, m->path))
        rvn_actor3d_slot_step(cache, slot, model_path, "stand", 4u, 0);

    alpha = isfinite(alpha) ? fminf(1.0f, fmaxf(0.0f, alpha)) : 1.0f;
    float render_yaw = alpha >= 1.0f ? slot->cur_yaw :
        wrap_2pi(slot->snap_cur_yaw + shortest_arc_delta(slot->snap_cur_yaw, slot->cur_yaw) * alpha);
    int interp_cur = alpha < 1.0f && slot->snap_cur_state == slot->cur_state;
    int interp_prev = alpha < 1.0f && slot->snap_prev_state == slot->prev_state;
    float render_anim_frame = interp_cur ? interp_frame(m, slot->cur_state,
        slot->snap_anim_frame, slot->anim_frame, slot->cur_loop, alpha) : slot->anim_frame;
    float render_prev_frame = interp_prev ? interp_frame(m, slot->prev_state,
        slot->snap_prev_frame, slot->prev_frame, slot->prev_loop, alpha) : slot->prev_frame;
    float render_blend = interp_cur ?
        slot->snap_blend_alpha + (slot->blend_alpha - slot->snap_blend_alpha) * alpha :
        slot->blend_alpha;

    int pose_cached = slot->pose_valid && slot->rgba && slot->depth && slot->normals &&
        slot->pose_w == m->w && slot->pose_h == m->h &&
        strcmp(slot->pose_model_path, m->path) == 0 &&
        strcmp(slot->pose_equip_weapon_path, slot->equip_weapon_path) == 0 &&
        slot->pose_armor_tint[0] == slot->has_armor_tint &&
        slot->pose_armor_tint[1] == slot->armor_tint_r &&
        slot->pose_armor_tint[2] == slot->armor_tint_g &&
        slot->pose_armor_tint[3] == slot->armor_tint_b &&
        slot->pose_cur_state == slot->cur_state && slot->pose_hide_weapon == slot->hide_weapon &&
        fabsf(slot->pose_anim_frame - render_anim_frame) < 1e-4f &&
        fabsf(slot->pose_blend_alpha - render_blend) < 1e-4f &&
        fabsf(shortest_arc_delta(slot->pose_yaw, render_yaw)) < 1e-4f &&
        ((render_blend >= 1.0f && slot->pose_blend_alpha >= 1.0f) ||
         (slot->pose_prev_state == slot->prev_state &&
          fabsf(slot->pose_prev_frame - render_prev_frame) < 1e-4f));
    if (!pose_cached) {
        slot->pose_valid = 0;
        const int32_t w = (int32_t)m->w, h = (int32_t)m->h;
        const int ss = ss_dims_fit(w, h);
        if (ss ? !ensure_ss_scratch(cache, m->info.bone_count, w, h, 1)
               : !scratch(cache, m->info.bone_count, w, h)) return 0;
        if (!slot->rgba || !slot->depth || !slot->normals ||
            slot->w != m->w || slot->h != m->h) {
            size_t pixels = (size_t)m->w * m->h;
            uint8_t *rgba = malloc(pixels * 4u);
            float *depth = malloc(pixels * sizeof *depth);
            int8_t *normals = malloc(pixels * 3u);
            if (!rgba || !depth || !normals) {
                free(rgba); free(depth); free(normals);
                return 0;
            }
            free(slot->rgba); free(slot->depth); free(slot->normals);
            slot->rgba = rgba;
            slot->depth = depth;
            slot->normals = normals;
            slot->w = m->w; slot->h = m->h;
        }
        slot->regx = m->regx; slot->regy = m->regy;
        uint32_t count;
        if (rvn_cgsr_i3d_eval_trs(&m->c, slot->cur_state, render_anim_frame,
            slot->cur_loop, cache->bones, cache->bone_cap, &count) != RVN_CGSR_OK) return 0;
        if (render_blend < 1.0f) {
            if (rvn_cgsr_i3d_eval_trs(&m->c, slot->prev_state, render_prev_frame,
                slot->prev_loop, cache->prev, cache->bone_cap, NULL) != RVN_CGSR_OK) return 0;
            rvn_cgsr_i3d_blend_trs(cache->prev, cache->bones, count, render_blend, cache->bones);
        }
        struct prepared_weapon pw = {0};
        const int custom_weapon = !slot->hide_weapon &&
            prepare_weapon_attach(&pw, cache, slot->equip_weapon_path, m, cache->bones, count);
        const int32_t factor = ss ? 2 : 1;
        const float raster_scale = (float)factor;
        const int light_mode = RVN_I3D_LIGHT_UNLIT_ALBEDO;
        uint8_t *rgba = ss ? cache->ss_rgba : slot->rgba;
        float *depth = ss ? cache->ss_zbuf : slot->depth;
        int8_t *normals = ss ? cache->ss_norm : slot->normals;
        if (rvn_cgsr_i3d_raster_trs_gbuf(&m->c, cache->bones, count, render_yaw, raster_scale, 0,
            (slot->hide_weapon || custom_weapon) ? m->weapon_obj_mask : UINT64_C(0),
            &m->tex, light_mode, rgba, depth, normals, cache->depth, w * factor, h * factor,
            slot->regx * factor, slot->regy * factor) != RVN_CGSR_OK) { prepared_weapon_free(&pw); return 0; }
        if (slot->has_armor_tint)
            apply_armor_tint(rgba, (uint32_t)(w * factor), (uint32_t)(h * factor),
                slot->armor_tint_r, slot->armor_tint_g, slot->armor_tint_b);
        if (custom_weapon && rvn_cgsr_i3d_raster_trs_attach(&pw.wm->c, pw.bones, pw.count,
            pw.attach_mat, render_yaw, raster_scale, &pw.wm->tex, light_mode, rgba, depth,
            normals, cache->depth, w * factor, h * factor, slot->regx * factor,
            slot->regy * factor) != RVN_CGSR_OK) {
            if (rvn_cgsr_i3d_raster_trs_gbuf(&m->c, cache->bones, count, render_yaw, raster_scale, 0,
                UINT64_C(0), &m->tex, light_mode, rgba, depth, normals, cache->depth,
                w * factor, h * factor, slot->regx * factor, slot->regy * factor) != RVN_CGSR_OK) {
                prepared_weapon_free(&pw); return 0;
            }
            if (slot->has_armor_tint)
                apply_armor_tint(rgba, (uint32_t)(w * factor), (uint32_t)(h * factor),
                    slot->armor_tint_r, slot->armor_tint_g, slot->armor_tint_b);
        }
        prepared_weapon_free(&pw);
        if (ss) resolve_ss(cache, slot->w, slot->h, slot->rgba, slot->depth, slot->normals);
        build_pose_shadow(slot);

        uint32_t y0 = 0, y1 = slot->h;
        while (y0 < y1 && !row_has_alpha(slot, y0)) ++y0;
        if (y0 == y1) {
            y0 = 0;
            y1 = 1;
        } else {
            while (y1 > y0 + 1u && !row_has_alpha(slot, y1 - 1u)) --y1;
        }
        slot->pose_cur_state = slot->cur_state;
        slot->pose_prev_state = slot->prev_state;
        slot->pose_anim_frame = render_anim_frame;
        slot->pose_prev_frame = render_prev_frame;
        slot->pose_blend_alpha = render_blend;
        slot->pose_yaw = render_yaw;
        slot->pose_hide_weapon = slot->hide_weapon;
        slot->pose_w = m->w;
        slot->pose_h = m->h;
        slot->pose_y0 = y0;
        slot->pose_y1 = y1;
        copy_text(slot->pose_model_path, sizeof slot->pose_model_path, m->path);
        copy_text(slot->pose_equip_weapon_path, sizeof slot->pose_equip_weapon_path,
            slot->equip_weapon_path);
        slot->pose_armor_tint[0] = slot->has_armor_tint;
        slot->pose_armor_tint[1] = slot->armor_tint_r;
        slot->pose_armor_tint[2] = slot->armor_tint_g;
        slot->pose_armor_tint[3] = slot->armor_tint_b;
        slot->pose_valid = 1;
    }
    /* Class identity affects simulation, not the model's material colours. */
    (void)class_id;
    const uint32_t y0 = 0u;
    const uint32_t y1 = crop_y ? slot->pose_y1 : slot->h;
    size_t crop_offset = (size_t)y0 * slot->w;
    *out_sprite = (struct rvn_world_sprite){
        .x = world_x, .y = world_y, .z = world_z, .w = slot->w,
        .h = y1 - y0,
        .regx = slot->regx, .regy = slot->regy - (int32_t)y0,
        .rgba = slot->rgba + crop_offset * 4u,
        .actor_depth = slot->depth + crop_offset, .actor_normals = slot->normals + crop_offset * 3u,
        .tint_r = 255, .tint_g = 255, .tint_b = 255,
        .flags = (uint8_t)(flags | RVN_SPRITE_FLAG_ACTOR3D)
    };
    return 1;
}

int rvn_actor3d_slot_render_at(struct rvn_actor3d_cache *cache,
    struct rvn_actor3d_slot *slot, const char *model_path,
    int32_t world_x, int32_t world_y, int32_t world_z,
    uint8_t class_id, uint8_t flags, float alpha, struct rvn_world_sprite *out_sprite)
{
    return slot_render_impl(cache, slot, model_path, world_x, world_y, world_z,
        class_id, flags, alpha, 1, out_sprite);
}

int rvn_actor3d_slot_render(struct rvn_actor3d_cache *cache,
    struct rvn_actor3d_slot *slot, const char *model_path,
    int32_t world_x, int32_t world_y, int32_t world_z,
    uint8_t class_id, uint8_t flags, struct rvn_world_sprite *out_sprite)
{
    return slot_render_impl(cache, slot, model_path, world_x, world_y, world_z,
        class_id, flags, 1.0f, 0, out_sprite);
}

void rvn_actor3d_shadow_sprite(const struct rvn_actor3d_cache *cache,
    int32_t world_x, int32_t world_y, int32_t world_z, struct rvn_world_sprite *out_shadow)
{
    if (!out_shadow) return;
    memset(out_shadow, 0, sizeof *out_shadow);
    if (!cache) return;
    *out_shadow = (struct rvn_world_sprite){
        .x = world_x, .y = world_y, .z = world_z, .w = 44, .h = 22,
        .regx = 22, .regy = 11, .rgba = cache->shadow,
        .tint_r = 255, .tint_g = 255, .tint_b = 255,
        .flags = RVN_SPRITE_FLAG_SHADOW
    };
}

void rvn_actor3d_slot_shadow_sprite(const struct rvn_actor3d_cache *cache,
    const struct rvn_actor3d_slot *slot,
    int32_t world_x, int32_t world_y, int32_t world_z,
    struct rvn_world_sprite *out_shadow)
{
    if (!out_shadow) return;
    if (slot && slot->shadow_rgba && slot->pose_valid && slot->shadow_w && slot->shadow_h) {
        *out_shadow = (struct rvn_world_sprite){
            .x = world_x, .y = world_y, .z = world_z,
            .w = slot->shadow_w, .h = slot->shadow_h,
            .regx = slot->shadow_regx, .regy = slot->shadow_regy,
            .rgba = slot->shadow_rgba,
            .tint_r = 255, .tint_g = 255, .tint_b = 255,
            .flags = RVN_SPRITE_FLAG_SHADOW
        };
    } else {
        rvn_actor3d_shadow_sprite(cache, world_x, world_y, world_z, out_shadow);
    }
}

int rvn_actor3d_render_rgba(struct rvn_actor3d_cache *cache,
    const char *model_path, const char *req_state, float anim_frame,
    float yaw_rad, float scale_mul, uint8_t *dst_rgba,
    int32_t w, int32_t h, int32_t regx, int32_t regy)
{
    return rvn_actor3d_render_rgba_ex(cache, model_path, req_state, anim_frame,
        yaw_rad, scale_mul, 1, 0, dst_rgba, w, h, regx, regy);
}

int rvn_actor3d_render_rgba_gear(struct rvn_actor3d_cache *cache,
    const char *model_path, const char *req_state, float anim_frame,
    float yaw_rad, float scale_mul, int show_weapon, int warm_paperdoll,
    const char *equip_weapon_path, uint8_t has_armor_tint,
    uint8_t tint_r, uint8_t tint_g, uint8_t tint_b,
    uint8_t *dst_rgba, int32_t w, int32_t h, int32_t regx, int32_t regy)
{
    (void)warm_paperdoll;
    struct actor3d_model *m = get_model(cache, model_path);
    if (!m || !dst_rgba || !isfinite(scale_mul)) return 0;
    const int ss = ss_dims_fit(w, h) && scale_mul <= FLT_MAX / 2.0f &&
        regx >= INT32_MIN / 2 && regx <= INT32_MAX / 2 &&
        regy >= INT32_MIN / 2 && regy <= INT32_MAX / 2;
    if (ss ? !ensure_ss_scratch(cache, m->info.bone_count, w, h, 0)
           : !scratch(cache, m->info.bone_count, w, h)) return 0;
    int loop = 1;
    uint32_t state = 0, count;
    /* Item previews request stand or the first state when stand is absent. */
    if (req_state)
        state = rvn_actor3d_resolve_state(&m->c, req_state, &loop);
    else
        (void)rvn_cgsr_find_state(&m->c, "stand", &state);
    if (rvn_cgsr_i3d_eval_trs(&m->c, state, anim_frame, loop,
        cache->bones, cache->bone_cap, &count) != RVN_CGSR_OK) return 0;
    struct prepared_weapon pw = {0};
    const int custom_weapon = show_weapon &&
        prepare_weapon_attach(&pw, cache, equip_weapon_path, m, cache->bones, count);
    const int32_t factor = ss ? 2 : 1;
    const float raster_scale = ss ? (scale_mul > 0.0f ? scale_mul : 1.0f) * 2.0f : scale_mul;
    const int light_mode = RVN_I3D_LIGHT_PAPERDOLL;
    uint8_t *rgba = ss ? cache->ss_rgba : dst_rgba;
    if (rvn_cgsr_i3d_raster_trs_gbuf(&m->c, cache->bones, count, yaw_rad, raster_scale,
        0, (!show_weapon || custom_weapon) ? m->weapon_obj_mask : UINT64_C(0),
        &m->tex, light_mode, rgba, NULL, NULL,
        cache->depth, w * factor, h * factor, regx * factor, regy * factor) != RVN_CGSR_OK) { prepared_weapon_free(&pw); return 0; }
    if (has_armor_tint)
        apply_armor_tint(rgba, (uint32_t)(w * factor), (uint32_t)(h * factor), tint_r, tint_g, tint_b);
    if (custom_weapon && rvn_cgsr_i3d_raster_trs_attach(&pw.wm->c, pw.bones, pw.count,
        pw.attach_mat, yaw_rad, raster_scale, &pw.wm->tex, light_mode, rgba, NULL, NULL,
        cache->depth, w * factor, h * factor, regx * factor, regy * factor) != RVN_CGSR_OK) {
        if (rvn_cgsr_i3d_raster_trs_gbuf(&m->c, cache->bones, count, yaw_rad, raster_scale,
            0, UINT64_C(0), &m->tex, light_mode, rgba, NULL, NULL, cache->depth,
            w * factor, h * factor, regx * factor, regy * factor) != RVN_CGSR_OK) {
            prepared_weapon_free(&pw); return 0;
        }
        if (has_armor_tint)
            apply_armor_tint(rgba, (uint32_t)(w * factor), (uint32_t)(h * factor), tint_r, tint_g, tint_b);
    }
    prepared_weapon_free(&pw);
    if (ss) resolve_ss(cache, (size_t)w, (size_t)h, dst_rgba, NULL, NULL);
    return 1;
}

int rvn_actor3d_render_rgba_ex(struct rvn_actor3d_cache *cache,
    const char *model_path, const char *req_state, float anim_frame,
    float yaw_rad, float scale_mul, int show_weapon, int warm_paperdoll,
    uint8_t *dst_rgba, int32_t w, int32_t h, int32_t regx, int32_t regy)
{
    return rvn_actor3d_render_rgba_gear(cache, model_path, req_state, anim_frame,
        yaw_rad, scale_mul, show_weapon, warm_paperdoll, NULL, 0, 0, 0, 0,
        dst_rgba, w, h, regx, regy);
}
