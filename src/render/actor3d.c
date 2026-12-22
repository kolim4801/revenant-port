/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "render/actor3d.h"
#include "vfs/vfs.h"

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
        float falloff = fmaxf(0, 1.0f - dx * dx - dy * dy);
        cache->shadow[((size_t)y * 44u + x) * 4u + 3u] =
            (uint8_t)(224.0f * falloff * falloff);
    }
    return cache;
}

void rvn_actor3d_cache_destroy(struct rvn_actor3d_cache *cache)
{
    if (!cache) return;
    clear_models(cache);
    free(cache->bones); free(cache->prev); free(cache->depth);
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
    memset(slot, 0, sizeof *slot);
}

static struct actor3d_model *get_model(struct rvn_actor3d_cache *cache, const char *path)
{
    char folded[256];
    if (!cache || !cache->vfs || !folded_path(path, folded)) return NULL;
    for (uint32_t i = 0; i < cache->count; ++i)
        if (!strcmp(cache->models[i].path, folded)) return &cache->models[i];
    if (cache->count == ACTOR3D_MODELS) return NULL;
    struct actor3d_model *m = &cache->models[cache->count];
    uint8_t *raw = NULL;
    size_t len = 0;
    if (rvn_vfs_read(cache->vfs, folded, RVN_CGSR_MAX_BYTES, &raw, &len) != RVN_VFS_OK)
        return NULL;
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

static void step_yaw(struct rvn_actor3d_slot *slot, float target, float dt)
{
    /* Fixed half-frame steps give identical turns at 30 and 60 Hz. The speed
       cap and velocity lag settle a quarter turn within seven reference frames. */
    while (dt > 0) {
        float h = fminf(dt, 0.5f);
        float delta = target - slot->cur_yaw;
        if (delta > ACTOR3D_PI) delta -= 2.0f * ACTOR3D_PI;
        if (delta < -ACTOR3D_PI) delta += 2.0f * ACTOR3D_PI;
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
    if (!slot->inited || strcmp(slot->model_path, m->path)) {
        rvn_actor3d_slot_free(slot);
        slot->cur_state = slot->prev_state = state;
        slot->cur_loop = slot->prev_loop = loop;
        slot->cur_yaw = target;
        slot->yaw_vel = 0;
        slot->blend_alpha = 1;
        slot->inited = 1;
        copy_text(slot->model_path, sizeof slot->model_path, m->path);
    } else if (slot->cur_state != state) {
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
    slot->cur_loop = loop;
    copy_text(slot->last_req, sizeof slot->last_req, req_state ? req_state : "stand");
    slot->target_yaw = target;
    float dt = isfinite(dt_frames) ? fminf(30.0f, fmaxf(0, dt_frames)) : 0;
    step_yaw(slot, target, dt);
    slot->anim_frame = advance_frame(m, state, slot->anim_frame, dt, loop);
    slot->prev_frame = advance_frame(m, slot->prev_state, slot->prev_frame, dt, slot->prev_loop);
    slot->blend_alpha = fminf(1, slot->blend_alpha + 0.20f * dt);
}

static int scratch(struct rvn_actor3d_cache *cache, uint32_t count, int32_t w, int32_t h)
{
    if (w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / (size_t)h / sizeof(float)) return 0;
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

int rvn_actor3d_slot_render(struct rvn_actor3d_cache *cache,
    struct rvn_actor3d_slot *slot, const char *model_path,
    int32_t world_x, int32_t world_y, int32_t world_z,
    uint8_t class_id, uint8_t flags, struct rvn_world_sprite *out_sprite)
{
    if (!slot || !out_sprite) return 0;
    memset(out_sprite, 0, sizeof *out_sprite);
    struct actor3d_model *m = get_model(cache, model_path);
    if (!m) return 0;
    if (!slot->inited || strcmp(slot->model_path, m->path))
        rvn_actor3d_slot_step(cache, slot, model_path, "stand", 4u, 0);
    if (!scratch(cache, m->info.bone_count, (int32_t)m->w, (int32_t)m->h)) return 0;
    if (!slot->rgba || !slot->depth || !slot->normals ||
        slot->w != m->w || slot->h != m->h) {
        uint8_t *rgba = realloc(slot->rgba, (size_t)m->w * m->h * 4u);
        if (!rgba) return 0;
        slot->rgba = rgba;
        float *depth = realloc(slot->depth, (size_t)m->w * m->h * sizeof(float));
        if (!depth) return 0;
        slot->depth = depth;
        int8_t *normals = realloc(slot->normals, (size_t)m->w * m->h * 3u);
        if (!normals) return 0;
        slot->normals = normals;
        slot->w = m->w; slot->h = m->h;
    }
    slot->regx = m->regx; slot->regy = m->regy;
    uint32_t count;
    if (rvn_cgsr_i3d_eval_trs(&m->c, slot->cur_state, slot->anim_frame,
        slot->cur_loop, cache->bones, cache->bone_cap, &count) != RVN_CGSR_OK) return 0;
    if (slot->blend_alpha < 1) {
        if (rvn_cgsr_i3d_eval_trs(&m->c, slot->prev_state, slot->prev_frame,
            slot->prev_loop, cache->prev, cache->bone_cap, NULL) != RVN_CGSR_OK) return 0;
        rvn_cgsr_i3d_blend_trs(cache->prev, cache->bones, count, slot->blend_alpha, cache->bones);
    }
    if (rvn_cgsr_i3d_raster_trs_gbuf(&m->c, cache->bones, count, slot->cur_yaw, 1, 0,
        slot->hide_weapon ? m->weapon_obj_mask : UINT64_C(0),
        &m->tex, RVN_I3D_LIGHT_UNLIT_ALBEDO, slot->rgba, slot->depth, slot->normals,
        cache->depth, (int32_t)slot->w, (int32_t)slot->h,
        slot->regx, slot->regy) != RVN_CGSR_OK) return 0;
    /* Class identity affects simulation, not the model's material colours. */
    (void)class_id;
    *out_sprite = (struct rvn_world_sprite){
        .x = world_x, .y = world_y, .z = world_z, .w = slot->w, .h = slot->h,
        .regx = slot->regx, .regy = slot->regy, .rgba = slot->rgba,
        .actor_depth = slot->depth, .actor_normals = slot->normals,
        .tint_r = 255, .tint_g = 255, .tint_b = 255,
        .flags = (uint8_t)(flags | RVN_SPRITE_FLAG_ACTOR3D)
    };
    return 1;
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

int rvn_actor3d_render_rgba(struct rvn_actor3d_cache *cache,
    const char *model_path, const char *req_state, float anim_frame,
    float yaw_rad, float scale_mul, uint8_t *dst_rgba,
    int32_t w, int32_t h, int32_t regx, int32_t regy)
{
    return rvn_actor3d_render_rgba_ex(cache, model_path, req_state, anim_frame,
        yaw_rad, scale_mul, 1, 0, dst_rgba, w, h, regx, regy);
}

int rvn_actor3d_render_rgba_ex(struct rvn_actor3d_cache *cache,
    const char *model_path, const char *req_state, float anim_frame,
    float yaw_rad, float scale_mul, int show_weapon, int warm_paperdoll,
    uint8_t *dst_rgba, int32_t w, int32_t h, int32_t regx, int32_t regy)
{
    struct actor3d_model *m = get_model(cache, model_path);
    if (!m || !dst_rgba || !scratch(cache, m->info.bone_count, w, h)) return 0;
    int loop;
    uint32_t state = rvn_actor3d_resolve_state(&m->c, req_state, &loop), count;
    if (rvn_cgsr_i3d_eval_trs(&m->c, state, anim_frame, loop,
        cache->bones, cache->bone_cap, &count) != RVN_CGSR_OK) return 0;
    if (rvn_cgsr_i3d_raster_trs_gbuf(&m->c, cache->bones, count, yaw_rad, scale_mul,
        0, show_weapon ? UINT64_C(0) : m->weapon_obj_mask, &m->tex,
        RVN_I3D_LIGHT_PAPERDOLL,
        dst_rgba, NULL, NULL, cache->depth, w, h, regx, regy) != RVN_CGSR_OK) return 0;
    (void)warm_paperdoll;
    return 1;
}
