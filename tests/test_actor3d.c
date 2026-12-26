/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "core/core.h"
#include "fmt/cgsr.h"
#include "render/actor3d.h"
#include "render/render.h"
#include "ui/hud_art.h"
#include "ui/screen.h"
#include "ui/ui.h"
#include "vfs/vfs.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do {                                                        \
    if (!(cond)) {                                                              \
        fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
        exit(EXIT_FAILURE);                                                     \
    }                                                                           \
} while (0)

static size_t count_opaque_pixels(const uint8_t *rgba, uint32_t w, uint32_t h)
{
    size_t opaque = 0;
    for (size_t i = 0; i < (size_t)w * h; ++i)
        if (rgba[i * 4u + 3u] != 0u)
            ++opaque;
    return opaque;
}

static void check_shortest_arc_euler_blend(void)
{
    struct rvn_cgsr_i3d_trs a = { .r = { 3.0f, 0.1f, -3.1f }, .s = { 1.0f, 1.0f, 1.0f } };
    struct rvn_cgsr_i3d_trs b = { .r = { -3.0f, 0.3f, 3.1f }, .s = { 1.0f, 1.0f, 1.0f } };
    struct rvn_cgsr_i3d_trs out = {0};

    rvn_cgsr_i3d_blend_trs(&a, &b, 1u, 0.5f, &out);
    /* Short arc between 3.0 and -3.0 wraps across +-pi rather than passing through 0. */
    CHECK(fabsf(out.r[0]) > 2.8f);
    CHECK(fabsf(out.r[1] - 0.2f) < 0.01f);
    CHECK(fabsf(out.r[2]) > 3.0f);
}

/* Independent double-precision quaternion reference for Rz * Ry * Rx. */
static void reference_quat(const float r[3], double q[4])
{
    const double cx = cos(r[0] * 0.5), sx = sin(r[0] * 0.5);
    const double cy = cos(r[1] * 0.5), sy = sin(r[1] * 0.5);
    const double cz = cos(r[2] * 0.5), sz = sin(r[2] * 0.5);
    q[0] = sx * cy * cz - cx * sy * sz;
    q[1] = cx * sy * cz + sx * cy * sz;
    q[2] = cx * cy * sz - sx * sy * cz;
    q[3] = cx * cy * cz + sx * sy * sz;
}

static void check_rotation_midpoint(const struct rvn_cgsr_i3d_trs *a,
                                    const struct rvn_cgsr_i3d_trs *b)
{
    struct rvn_cgsr_i3d_trs out = {0};
    double qa[4], qb[4], actual[4], midpoint[4], dot = 0.0, len = 0.0;
    reference_quat(a->r, qa);
    reference_quat(b->r, qb);
    for (unsigned i = 0; i < 4u; ++i) dot += qa[i] * qb[i];
    /* Normalized shortest-arc sum is the exact SLERP midpoint. */
    for (unsigned i = 0; i < 4u; ++i) {
        midpoint[i] = qa[i] + (dot < 0.0 ? -qb[i] : qb[i]);
        len += midpoint[i] * midpoint[i];
    }
    rvn_cgsr_i3d_blend_trs(a, b, 1u, 0.5f, &out);
    reference_quat(out.r, actual);
    dot = 0.0;
    for (unsigned i = 0; i < 4u; ++i) dot += midpoint[i] * actual[i] / sqrt(len);
    /* Quaternion dot gives the relative rotation matrix's angular error. */
    CHECK(2.0 * acos(fmin(1.0, fabs(dot))) < 0.017453292519943295);
}

static void check_synthetic_blend_regressions(void)
{
    struct rvn_cgsr invalid = {0};
    struct rvn_cgsr_i3d_trs a = {
        .t = { -4.0f, 2.0f, 8.0f }, .r = { 0.0f, -1.5707963f, 0.0f },
        .s = { 1.0f, 2.0f, 3.0f }
    };
    struct rvn_cgsr_i3d_trs b = {
        .t = { 8.0f, -6.0f, 4.0f }, .r = { 2.8f, -1.5707963f, -2.8f },
        .s = { 3.0f, 4.0f, 5.0f }
    };
    struct rvn_cgsr_i3d_trs out = {0};
    CHECK(rvn_cgsr_i3d_state_closes_loop(NULL, 0u) == 0);
    CHECK(rvn_cgsr_i3d_state_closes_loop(&invalid, 0u) == 0);
    check_rotation_midpoint(&a, &b);
    rvn_cgsr_i3d_blend_trs(&a, &b, 1u, 0.25f, &out);
    for (unsigned i = 0; i < 3u; ++i) {
        CHECK(fabsf(out.t[i] - (0.75f * a.t[i] + 0.25f * b.t[i])) < 0.00001f);
        CHECK(fabsf(out.s[i] - (0.75f * a.s[i] + 0.25f * b.s[i])) < 0.00001f);
    }
}

static void check_shadow_sprite(void)
{
    struct rvn_actor3d_cache *cache = rvn_actor3d_cache_create(NULL);
    CHECK(cache != NULL);

    struct rvn_world_sprite sh = {0};
    rvn_actor3d_shadow_sprite(cache, 120, -40, 10, &sh);
    CHECK(sh.x == 120 && sh.y == -40 && sh.z == 10);
    CHECK(sh.w == 44u && sh.h == 22u && sh.regx == 22 && sh.regy == 11);
    CHECK((sh.flags & RVN_SPRITE_FLAG_SHADOW) != 0u);
    CHECK(sh.rgba != NULL);

    const uint8_t center_a = sh.rgba[(11u * 44u + 22u) * 4u + 3u];
    const uint8_t corner_a = sh.rgba[3u];
    CHECK(center_a > 120u && center_a > corner_a);
    rvn_actor3d_cache_destroy(cache);
}

static size_t vertical_opaque_span(const uint8_t *rgba, uint32_t w, uint32_t h)
{
    uint32_t min_y = h, max_y = 0u;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            if (rgba[((size_t)y * w + x) * 4u + 3u] != 0u) {
                if (y < min_y) min_y = y;
                if (y > max_y) max_y = y;
            }
        }
    }
    return min_y <= max_y ? (size_t)(max_y - min_y + 1u) : 0u;
}

static void put_u32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4u; ++i) p[i] = (uint8_t)(value >> (i * 8u));
}

static void check_object_mask(void)
{
    const size_t bytes = 60u + 65u * 48u;
    uint8_t *raw = calloc(1, bytes);
    CHECK(raw != NULL);
    struct rvn_cgsr c = {
        .kind = RVN_CGSR_KIND_MODEL3D, .raw = raw, .raw_len = bytes,
        .data_size = (uint32_t)bytes
    };
    put_u32(raw + 44, 65u);
    put_u32(raw + 48, 12u);
    memcpy(raw + 60, "SwoRD", sizeof "SwoRD");
    memcpy(raw + 60u + 63u * 48u, "sword", sizeof "sword");
    memcpy(raw + 60u + 64u * 48u, "sword", sizeof "sword");
    CHECK(rvn_cgsr_i3d_object_mask(&c, "sword") == (UINT64_C(1) | (UINT64_C(1) << 63)));
    CHECK(rvn_cgsr_i3d_object_mask(&c, "SWORD") == rvn_cgsr_i3d_object_mask(&c, "sword"));
    CHECK(rvn_cgsr_i3d_object_mask(&c, "swordfish") == 0u);
    CHECK(rvn_cgsr_i3d_object_mask(&c, NULL) == 0u);
    CHECK(rvn_cgsr_i3d_object_mask(NULL, "sword") == 0u);
    memset(raw + 60u + 62u * 48u, 'x', 32u);
    CHECK(rvn_cgsr_i3d_object_mask(&c, "sword") == 0u);
    memset(raw + 60u + 62u * 48u, 0, 32u);
    --c.data_size;
    CHECK(rvn_cgsr_i3d_object_mask(&c, "sword") == 0u);
    ++c.data_size;
    c.kind = RVN_CGSR_KIND_EFFECT3D;
    CHECK(rvn_cgsr_i3d_object_mask(&c, "sword") == 0u);
    rvn_cgsr_free(&c);
}

static float yaw_delta(float a, float b)
{
    return atan2f(sinf(a - b), cosf(a - b));
}

static void check_continuous_yaw(struct rvn_actor3d_cache *cache, const char *model)
{
    const float tau = 6.28318530717958647692f;
    const float targets[] = {0.37f, 2.15f, 6.20f, 0.04f, 6.22f};
    struct rvn_actor3d_slot full = {0}, half = {0};
    rvn_actor3d_slot_step_yaw(cache, &full, model, "walk", -tau, 0);
    rvn_actor3d_slot_step_yaw(cache, &half, model, "walk", -tau, 0);
    CHECK(full.inited && full.cur_yaw >= 0 && full.cur_yaw < tau && full.yaw_vel == 0);
    for (size_t i = 0; i < sizeof targets / sizeof targets[0]; ++i) {
        for (unsigned frame = 0; frame < 20u; ++frame) {
            float before = full.cur_yaw;
            float error = yaw_delta(targets[i], before);
            rvn_actor3d_slot_step_yaw(cache, &full, model, "walk", targets[i], 1.0f);
            rvn_actor3d_slot_step_yaw(cache, &half, model, "walk", targets[i], 0.5f);
            rvn_actor3d_slot_step_yaw(cache, &half, model, "walk", targets[i], 0.5f);
            CHECK(full.cur_yaw >= 0 && full.cur_yaw < tau);
            CHECK(fabsf(yaw_delta(full.cur_yaw, before)) <= 0.3201f);
            CHECK(fabsf(full.yaw_vel) <= 0.3201f);
            CHECK(fabsf(yaw_delta(targets[i], full.cur_yaw)) <= fabsf(error) + 0.00001f);
            CHECK(error * yaw_delta(targets[i], full.cur_yaw) >= -0.00001f);
            CHECK(fabsf(yaw_delta(full.cur_yaw, half.cur_yaw)) < 0.00001f);
            CHECK(fabsf(full.yaw_vel - half.yaw_vel) < 0.00001f);
            if (frame == 0u) CHECK(fabsf(yaw_delta(targets[i], full.cur_yaw)) > 0.02f);
        }
        CHECK(fabsf(yaw_delta(targets[i], full.cur_yaw)) < 0.02f);
    }
    float before = full.cur_yaw, anim_before = full.anim_frame;
    const float invalid_dt[] = {-1.0f, NAN, INFINITY, 0.0f};
    for (size_t i = 0; i < sizeof invalid_dt / sizeof invalid_dt[0]; ++i) {
        rvn_actor3d_slot_step_yaw(cache, &full, model, "walk", 2.15f, invalid_dt[i]);
        CHECK(full.cur_yaw == before && full.anim_frame == anim_before);
    }
    rvn_actor3d_slot_step_yaw(cache, &full, model, "walk", 0.37f + tau, 1000000.0f);
    CHECK(fabsf(yaw_delta(0.37f, full.cur_yaw)) < 0.02f);
    rvn_actor3d_slot_step_yaw(cache, &full, model, "swing", 0.37f, 0.0f);
    CHECK(full.blend_alpha == 0);
    rvn_actor3d_slot_step_yaw(cache, &full, model, "swing", 0.37f, 1.0f);
    CHECK(fabsf(full.blend_alpha - 0.20f) < 0.00001f);
    full.hide_weapon = 1;
    rvn_actor3d_slot_free(&full);
    CHECK(full.yaw_vel == 0 && full.hide_weapon == 0 && full.inited == 0);
    rvn_actor3d_slot_free(&half);
}

static void check_weapon_toggle(struct rvn_actor3d_cache *cache)
{
    enum { W = 128, H = 224, BYTES = W * H * 4 };
    uint8_t *shown = malloc(BYTES), *hidden = malloc(BYTES), *warm = malloc(BYTES);
    CHECK(shown && hidden && warm);
    CHECK(rvn_actor3d_render_rgba_ex(cache, "Imagery/Chars/locke.i3d", "stand",
        1.5f, 3.14159265f, 1.62f, 1, 0, shown, W, H, 64, 202) == 1);
    CHECK(rvn_actor3d_render_rgba_ex(cache, "Imagery/Chars/locke.i3d", "stand",
        1.5f, 3.14159265f, 1.62f, 0, 0, hidden, W, H, 64, 202) == 1);
    CHECK(rvn_actor3d_render_rgba_ex(cache, "Imagery/Chars/locke.i3d", "stand",
        1.5f, 3.14159265f, 1.62f, 0, 1, warm, W, H, 64, 202) == 1);
    CHECK(memcmp(shown, hidden, BYTES) != 0);
    CHECK(count_opaque_pixels(hidden, W, H) > 200u);
    uint32_t top = H, bottom = 0;
    for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
        if (!hidden[((size_t)y * W + x) * 4u + 3u]) continue;
        if (y < top) top = y;
        if (y > bottom) bottom = y;
    }
    CHECK(top < bottom);
    size_t head = 0, feet = 0;
    for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
        size_t off = ((size_t)y * W + x) * 4u;
        CHECK(hidden[off + 3u] == warm[off + 3u]);
        if (!hidden[off + 3u]) continue;
        CHECK(warm[off] == hidden[off] && warm[off + 1u] == hidden[off + 1u] &&
              warm[off + 2u] == hidden[off + 2u]);
        if (memcmp(shown + off, hidden + off, 4u) == 0) {
            if (y < top + (bottom - top + 1u) / 8u) ++head;
            if (y > bottom - (bottom - top + 1u) / 8u) ++feet;
        }
    }
    CHECK(head > 0u && feet > 0u);
    free(warm); free(hidden); free(shown);
}

static size_t count_hud_region(const struct rvn_frame *fb,
                              uint32_t x0, uint32_t y0, uint32_t w, uint32_t h)
{
    CHECK(x0 + w <= fb->w && y0 + h <= fb->h);
    size_t count = 0;
    for (uint32_t y = y0; y < y0 + h; ++y) {
        for (uint32_t x = x0; x < x0 + w; ++x) {
            const uint8_t *p = fb->px + ((size_t)y * fb->w + x) * 4u;
            if (p[3] == 255u && (p[0] || p[1] || p[2]))
                ++count;
        }
    }
    return count;
}

static int hud_region_differs(const struct rvn_frame *fb, const uint8_t *before,
                             uint32_t x0, uint32_t y0, uint32_t w, uint32_t h)
{
    for (uint32_t y = y0; y < y0 + h; ++y) {
        const size_t off = ((size_t)y * fb->w + x0) * 4u;
        if (memcmp(fb->px + off, before + off, (size_t)w * 4u) != 0)
            return 1;
    }
    return 0;
}

static void check_hud_render(struct rvn_hud_art *art,
                             struct rvn_actor3d_cache *cache)
{
    struct rvn_frame fb = {0};
    CHECK(rvn_frame_alloc(&fb, 640u, 480u) == 0);
    const size_t bytes = (size_t)fb.w * fb.h * 4u;
    uint8_t *before = malloc(bytes);
    CHECK(before != NULL);
    struct rvn_ui_hud_state hud = {
        .hp = 75, .max_hp = 100, .mana = 25, .max_mana = 50,
        .stamina = 30, .max_stamina = 40, .level = 1,
        .actor_name = "Locke", .target_name = "Spellsword",
        .target_hp = 35, .target_max_hp = 60
    };
    CHECK(hud.armed == 0u);
    for (unsigned armed = 0; armed < 2u; ++armed) {
        memset(fb.px, 0, bytes);
        hud.armed = (uint8_t)armed;
        CHECK(rvn_hud_art_draw_hud(art, &fb, NULL, &hud, cache, "The Keep",
            "Welcome back from the dead, Revenant.", 0u, NULL,
            "Normal The Keep +2 Lv /p1", "Surge active") == 0);
        CHECK(count_hud_region(&fb, 0, 0, 201, 81) > 0u);
        CHECK(count_hud_region(&fb, 0, 420, 201, 60) > 0u);
        CHECK(count_hud_region(&fb, 452, 0, 188, 480) > 0u);
        CHECK(count_hud_region(&fb, 400, 176, 52, 232) > 0u);
        if (!armed) {
            memcpy(before, fb.px, bytes);
        } else {
            CHECK(hud_region_differs(&fb, before, 482, 64, 114, 224));
            CHECK(hud_region_differs(&fb, before, 400, 252, 52, 38));
        }
    }

    /* Menu smoke is independent of HUD pixels left in the framebuffer. */
    struct rvn_screen_mgr scr;
    rvn_screen_init(&scr, 640, 480);
    CHECK(rvn_screen_replace(&scr, RVN_SCREEN_MAIN_MENU) == 0);
    memset(fb.px, 0, bytes);
    CHECK(rvn_hud_art_draw_menu(art, &fb, &scr, NULL) == 0);
    CHECK(count_hud_region(&fb, 0, 0, 640, 480) > 0u);
    CHECK(count_hud_region(&fb, 8, 464, 100, 12) > 0u);
    memcpy(before, fb.px, bytes);
    scr.focus[scr.depth - 1u] = 1u;
    memset(fb.px, 0, bytes);
    CHECK(rvn_hud_art_draw_menu(art, &fb, &scr, NULL) == 0);
    CHECK(memcmp(before, fb.px, bytes) != 0);
    free(before);
    rvn_frame_free(&fb);
}

static void check_locke_regressions(const struct rvn_cgsr *c, uint32_t walkf_idx)
{
    const uint32_t count = rvn_cgsr_i3d_object_count(c);
    struct rvn_cgsr_i3d_trs *a = calloc(count, sizeof *a);
    struct rvn_cgsr_i3d_trs *b = calloc(count, sizeof *b);
    uint32_t slam, runf, actual = 0;
    CHECK(count > 20u && a != NULL && b != NULL);
    CHECK(rvn_cgsr_find_state(c, "impyhagoroslam", &slam) == 1);
    CHECK(rvn_cgsr_i3d_state_frame_count(c, slam) > 39u);
    CHECK(rvn_cgsr_i3d_eval_trs(c, slam, 38.0f, 0, a, count, &actual) == RVN_CGSR_OK);
    CHECK(actual > 20u);
    CHECK(rvn_cgsr_i3d_eval_trs(c, slam, 39.0f, 0, b, count, &actual) == RVN_CGSR_OK);
    CHECK(actual > 20u);
    CHECK(fabsf(a[20].t[2] - 167.262f) < 1.0f && fabsf(b[20].t[2] - 124.750f) < 1.0f);
    CHECK(fabsf(b[20].t[0] - a[20].t[0]) < 25.0f && fabsf(b[20].t[1] - a[20].t[1]) < 50.0f);
    const uint32_t slam_frames = rvn_cgsr_i3d_state_frame_count(c, slam);
    for (uint32_t f = 0; f + 1u < slam_frames; ++f) {
        CHECK(rvn_cgsr_i3d_eval_trs(c, slam, (float)f, 0, a, count, &actual) == RVN_CGSR_OK);
        CHECK(rvn_cgsr_i3d_eval_trs(c, slam, (float)(f + 1u), 0, b, count, &actual) == RVN_CGSR_OK);
        for (unsigned i = 0; i < 3u; ++i)
            CHECK(fabsf(b[20].t[i] - a[20].t[i]) < 70.0f);
    }
    CHECK(rvn_cgsr_find_state(c, "runf", &runf) == 1);
    CHECK(rvn_cgsr_i3d_state_closes_loop(c, walkf_idx) == 1);
    CHECK(rvn_cgsr_i3d_state_closes_loop(c, runf) == 0);
    const char *transitions[][2] = {
        { "walk", "walkf" }, { "walkf", "runf" }, { "combat", "swing" }
    };
    for (size_t i = 0; i < sizeof transitions / sizeof transitions[0]; ++i) {
        uint32_t from, to;
        CHECK(rvn_cgsr_find_state(c, transitions[i][0], &from) == 1);
        CHECK(rvn_cgsr_find_state(c, transitions[i][1], &to) == 1);
        CHECK(rvn_cgsr_i3d_eval_trs(c, from, 0.0f, 0, a, count, &actual) == RVN_CGSR_OK);
        CHECK(actual > 20u);
        CHECK(rvn_cgsr_i3d_eval_trs(c, to, 0.0f, 0, b, count, &actual) == RVN_CGSR_OK);
        CHECK(actual > 20u);
        check_rotation_midpoint(&a[20], &b[20]);
    }
    free(b);
    free(a);
}

static void check_owner_assets(const char *owner_dir)
{
    struct rvn_vfs *vfs = calloc(1, sizeof *vfs);
    CHECK(vfs != NULL);
    rvn_vfs_init(vfs);
    CHECK(rvn_vfs_mount_dir(vfs, owner_dir) == RVN_VFS_OK);
    CHECK(rvn_vfs_mount_zip_under(vfs, owner_dir, "imagery.rvi") == RVN_VFS_OK);
    CHECK(rvn_vfs_mount_zip_under(vfs, owner_dir, "resources.rvr") == RVN_VFS_OK);

    struct rvn_actor3d_cache *cache = rvn_actor3d_cache_create(vfs);
    CHECK(cache != NULL);
    CHECK(rvn_actor3d_has_model(cache, "Imagery/Chars/locke.i3d") == 1);

    uint8_t *locke_raw = NULL;
    size_t locke_len = 0;
    CHECK(rvn_vfs_read(vfs, "Imagery/Chars/locke.i3d", RVN_CGSR_MAX_BYTES,
                       &locke_raw, &locke_len) == RVN_VFS_OK);
    struct rvn_cgsr locke_c;
    rvn_cgsr_init(&locke_c);
    CHECK(rvn_cgsr_parse(locke_raw, locke_len, &locke_c) == RVN_CGSR_OK);
    CHECK(rvn_cgsr_i3d_object_mask(&locke_c, "sword") != 0u);
    free(locke_raw);
    uint32_t walkf_idx = 0, combat_idx = 0, combatf_idx = 0;
    int loop_stand = 0, loop_walk = 0, loop_cw = 0, loop_cs = 0;
    CHECK(rvn_cgsr_find_state(&locke_c, "walkf", &walkf_idx) == 1);
    check_locke_regressions(&locke_c, walkf_idx);
    CHECK(rvn_cgsr_find_state(&locke_c, "combat", &combat_idx) == 1);
    CHECK(rvn_cgsr_find_state(&locke_c, "combatf", &combatf_idx) == 1);
    const uint32_t st_stand = rvn_actor3d_resolve_state(&locke_c, "stand", &loop_stand);
    const uint32_t st_walk = rvn_actor3d_resolve_state(&locke_c, "walk", &loop_walk);
    const uint32_t st_cstand = rvn_actor3d_resolve_state(&locke_c, "combat_stand", &loop_cs);
    const uint32_t st_cwalk = rvn_actor3d_resolve_state(&locke_c, "combat_walk", &loop_cw);
    CHECK(st_stand != st_walk && st_walk == walkf_idx);
    CHECK(st_cstand == combat_idx && st_cwalk == combatf_idx);
    CHECK(loop_stand == 1 && loop_walk == 1 && loop_cs == 1 && loop_cw == 1);
    check_continuous_yaw(cache, "Imagery/Chars/locke.i3d");
    check_weapon_toggle(cache);
    rvn_cgsr_free(&locke_c);

    struct rvn_actor3d_slot slot = {0};
    rvn_actor3d_slot_step(cache, &slot, "Imagery/Chars/locke.i3d", "walk", 4u, 0.0f);
    const float yaw_south = slot.cur_yaw;
    rvn_actor3d_slot_step(cache, &slot, "Imagery/Chars/locke.i3d", "walk", 2u, 1.0f);
    /* Smooth turn advances gradually instead of snapping immediately from S to E. */
    CHECK(fabsf(slot.cur_yaw - yaw_south) > 0.1f);
    CHECK(fabsf(slot.cur_yaw - slot.target_yaw) > 0.05f);
    CHECK(slot.anim_frame > 0.5f);
    for (int t = 0; t < 6; ++t)
        rvn_actor3d_slot_step(cache, &slot, "Imagery/Chars/locke.i3d", "walk", 2u, 1.0f);
    CHECK(fabsf(slot.cur_yaw - slot.target_yaw) < 0.01f);

    rvn_actor3d_slot_step(cache, &slot, "Imagery/Chars/locke.i3d", "swing", 2u, 0.0f);
    CHECK(slot.blend_alpha < 0.99f);

    struct rvn_world_sprite sp = {0};
    CHECK(rvn_actor3d_slot_render(cache, &slot, "Imagery/Chars/locke.i3d",
                                  0, 0, 0, 0x0fu, 0u, &sp) == 1);
    CHECK(sp.w >= 192u && sp.h >= 192u && sp.rgba != NULL);
    CHECK(count_opaque_pixels(sp.rgba, sp.w, sp.h) > 200u);

    uint8_t *paperdoll = malloc(128u * 224u * 4u);
    CHECK(paperdoll != NULL);
    const float yaws[3] = { 0.0f, 1.5707963f, 3.14159265f };
    size_t min_span = SIZE_MAX, max_span = 0u;
    for (size_t i = 0; i < 3u; ++i) {
        CHECK(rvn_actor3d_render_rgba(cache, "Imagery/Chars/locke.i3d", "stand",
                                      1.5f, yaws[i], 1.62f, paperdoll,
                                      128, 224, 64, 202) == 1);
        CHECK(count_opaque_pixels(paperdoll, 128u, 224u) > 200u);
        const size_t span = vertical_opaque_span(paperdoll, 128u, 224u);
        if (span < min_span) min_span = span;
        if (span > max_span) max_span = span;
    }
    CHECK(min_span > 40u && max_span * 100u <= min_span * 115u);
    free(paperdoll);

    struct rvn_hud_art *art = rvn_hud_art_create();
    CHECK(art != NULL);
    CHECK(rvn_hud_art_load_vfs(art, vfs) == 0);
    CHECK(rvn_hud_art_has_menu(art) != 0);
    CHECK(rvn_hud_art_has_hud(art) != 0);
    check_hud_render(art, cache);

    struct rvn_frame overlay = {0};
    const char *labels[] = {"Sword", "Shield"};
    struct rvn_hud_shop shop = {.salesperson = "Merchant", .shop_type = "Shop",
                                .item_count = 2u, .item_labels = labels};
    struct rvn_hud_dialogue dialogue = {.speaker_name = "Sardok", .text = "Welcome",
                                        .choices = {"Yes", "No"}, .choice_count = 2u};
    rvn_frame_alloc(&overlay, 640u, 480u);
    CHECK(overlay.px != NULL);
    memset(overlay.px, 0, (size_t)overlay.w * overlay.h * 4u);
    CHECK(rvn_hud_art_draw_shop(art, &overlay, NULL, &shop) == 0);
    CHECK(count_hud_region(&overlay, 0u, 0u, 640u, 480u) > 0u);
    for (unsigned alpha = 128u; alpha <= 255u; alpha += 127u) {
        memset(overlay.px, 0, (size_t)overlay.w * overlay.h * 4u);
        dialogue.fade_alpha = (uint8_t)alpha;
        CHECK(rvn_hud_art_draw_dialogue(art, &overlay, NULL, cache, &dialogue) == 0);
        CHECK(count_hud_region(&overlay, 0u, 0u, 640u, 480u) > 0u);
    }
    rvn_frame_free(&overlay);

    rvn_hud_art_destroy(art);
    rvn_actor3d_slot_free(&slot);
    rvn_actor3d_cache_destroy(cache);
    rvn_vfs_destroy(vfs);
    free(vfs);
}

static void check_dialogue_overlay_smoke(void)
{
    struct rvn_hud_art *art = rvn_hud_art_create();
    struct rvn_frame fb = {0};
    rvn_frame_alloc(&fb, 640u, 480u);
    memset(fb.px, 0, (size_t)fb.w * fb.h * 4u);

    struct rvn_hud_dialogue dlg = {
        .speaker_name = "Sardok",
        .speaker_model_path = NULL,
        .text = "Welcome back from the dead, Revenant.",
        .choices = {"Who am I?", "Why am I here?"},
        .choice_count = 2u,
        .choice_focus = 0
    };
    CHECK(rvn_hud_art_draw_dialogue(art, &fb, NULL, NULL, &dlg) == 0);
    CHECK(count_hud_region(&fb, 6u, 101u, 446u, 120u) > 0u);
    CHECK(count_hud_region(&fb, 26u, 300u, 400u, 115u) > 0u);
    for (unsigned i = 0; i < 4u; ++i)
        CHECK(fb.px[((size_t)105u * fb.w + 440u) * 4u + i] == 0u);
    for (int choice = 0; choice < 2; ++choice) {
        int found = 0;
        for (int y = 300; y < 415; ++y) {
            if (rvn_hud_art_dialogue_hit_choice(art, 640u, 480u, NULL, &dlg, 100, y) != choice)
                continue;
            CHECK(rvn_hud_art_dialogue_hit_choice(art, 1280u, 960u, NULL, &dlg, 200, y * 2) == choice);
            found = 1;
        }
        CHECK(found);
    }
    CHECK(rvn_hud_art_dialogue_hit_choice(art, 640u, 480u, NULL, &dlg, 10, 10) == -1);
    CHECK(rvn_hud_art_dialogue_hit_choice(art, 1280u, 960u, NULL, &dlg, 10, 10) == -1);

    const char *labels[] = {"Sword", "Shield"};
    struct rvn_hud_shop shop = {.item_count = 2u, .item_labels = labels};
    memset(fb.px, 0, (size_t)fb.w * fb.h * 4u);
    CHECK(rvn_hud_art_draw_shop(art, &fb, NULL, &shop) == 0);
    CHECK(count_hud_region(&fb, 0u, 0u, 640u, 480u) > 0u);
    CHECK(rvn_hud_art_shop_hit(640u, 480u, &shop, 80, 100) == -2);
    CHECK(rvn_hud_art_shop_hit(640u, 480u, &shop, 350, 100) == -3);
    CHECK(rvn_hud_art_shop_hit(640u, 480u, &shop, 120, 132) == 0);
    CHECK(rvn_hud_art_shop_hit(640u, 480u, &shop, 120, 154) == 1);
    CHECK(rvn_hud_art_shop_hit(640u, 480u, &shop, 10, 10) == -1);
    memset(fb.px, 0, (size_t)fb.w * fb.h * 4u);
    CHECK(rvn_hud_art_draw_shop(NULL, &fb, NULL, &shop) == 0);
    CHECK(count_hud_region(&fb, 0u, 0u, 640u, 480u) > 0u);
    shop.item_count = 15u;
    shop.scroll = 4u;
    shop.focus = 4;
    CHECK(rvn_hud_art_shop_hit(640u, 480u, &shop, 120, 132) == 4);
    shop.focus = 10;
    CHECK(rvn_hud_art_shop_hit(640u, 480u, &shop, 120, 132) == 4);

    rvn_frame_free(&fb);
    rvn_hud_art_destroy(art);
}

int main(void)
{
    rvn_log_init(RVN_LOG_ERROR, NULL);
    check_dialogue_overlay_smoke();
    check_shortest_arc_euler_blend();
    check_synthetic_blend_regressions();
    check_shadow_sprite();
    check_object_mask();

    const char *owner = getenv("RVN_OWNER_DIR");
    if (owner && *owner)
        check_owner_assets(owner);

    rvn_log_close();
    puts("actor3d: gate ok");
    return 0;
}
