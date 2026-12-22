/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "core/core.h"
#include "platform/platform.h"
#include "render/render.h"
#include "ui/ui.h"
#include "ui/locale.h"
#include "vfs/vfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do {                                                      \
    if (!(cond)) {                                                            \
        fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
        exit(EXIT_FAILURE);                                                   \
    }                                                                         \
} while (0)

static uint64_t compose_pair(const struct rvn_scene *scene,
                             struct rvn_frame *fb1, struct rvn_frame *fb2)
{
    CHECK(rvn_scene_compose(scene, fb1) == 0);
    CHECK(rvn_scene_compose(scene, fb2) == 0);
    CHECK(memcmp(fb1->px, fb2->px, (size_t)fb1->w * fb1->h * 4) == 0);
    return rvn_frame_hash(fb1);
}

static void check_locale_value(const struct rvn_locale *locale,
                               const char *key, const char *expected)
{
    const char *value = rvn_locale_get(locale, key);
    CHECK(value != NULL && strcmp(value, expected) == 0);
}

static void synthetic_gate(void)
{
    struct rvn_frame fb1 = {0}, fb2 = {0};
    struct rvn_scene scene = {0};
    uint8_t white_px[8 * 8 * 4];
    CHECK(rvn_frame_alloc(&fb1, 320, 240) == 0);
    CHECK(rvn_frame_alloc(&fb2, 320, 240) == 0);
    memset(white_px, 255, sizeof white_px);

    const struct rvn_world_sprite sprites[] = {
        { .w = 8, .h = 8, .rgba = white_px },
        { .x = 24, .w = 8, .h = 8, .rgba = white_px,
          .flags = RVN_SPRITE_FLAG_TINT, .tint_r = 255, .tint_g = 100, .tint_b = 80 },
        { .x = 48, .w = 8, .h = 8, .rgba = white_px, .flags = RVN_SPRITE_FLAG_ADDITIVE },
        { .x = 72, .w = 8, .h = 8, .rgba = white_px, .flags = RVN_SPRITE_FLAG_SHADOW },
    };
    CHECK(rvn_scene_init(&scene, 320, 240, RVN_SCENE_PATTERN_WORLD) == 0);
    scene.world.sprites = sprites;
    scene.world.sprite_count = 1;
    const uint64_t h_base = compose_pair(&scene, &fb1, &fb2);

    const struct rvn_world_light lights[] = {
        { .radius = 120, .r = 255, .g = 200, .b = 140, .intensity = 220 },
        { .x = 80, .y = -40, .radius = 100, .r = 80, .g = 140, .b = 255, .intensity = 180 },
    };
    scene.world = (struct rvn_world_view){
        .sprites = sprites, .sprite_count = 4,
        .lights = lights, .light_count = 2,
        .ambient_enable = 1, .ambient_r = 40, .ambient_g = 40, .ambient_b = 60,
        .fade_r = 10, .fade_g = 12, .fade_b = 20, .fade_alpha = 64,
    };
    const uint64_t h_lit = compose_pair(&scene, &fb1, &fb2);
    CHECK(h_lit != h_base);
    scene.world.light_count = RVN_SCENE_MAX_WORLD_LIGHTS + 1;
    CHECK(rvn_scene_compose(&scene, &fb1) == -1);
    scene.world.light_count = 1;
    scene.world.lights = NULL;
    CHECK(rvn_scene_compose(&scene, &fb1) == -1);
    CHECK(rvn_frame_hash(&fb1) == h_lit);

    scene.world.lights = lights;
    scene.world.light_count = 2;
    const uint8_t fade_rgba[] = {10, 12, 20, 255};
    scene.world.fade_alpha = 255;
    scene.frame = 0x55u;
    CHECK(rvn_scene_compose(&scene, &fb1) == 0);
    CHECK(memcmp(fb1.px, fade_rgba, sizeof fade_rgba) == 0);
    CHECK(memcmp(fb1.px + (size_t)(fb1.w - 1) * 4, fade_rgba, sizeof fade_rgba) == 0);
    scene.world.fade_alpha = 64;
    scene.frame = 0;
    CHECK(rvn_scene_compose(&scene, &fb1) == 0);
    CHECK(rvn_frame_hash(&fb1) == h_lit);

    static const uint8_t english_def[] =
        "// Synthetic english.def\r\n"
        "GREETING \"Welcome to the village. \" \\ \r\n"
        "    \"Follow the road to the north gate.\"\r\n"
        "ESCAPES \"First\\n\\\"second\\\"\\\\third\"\r\n"
        "CP1252 \"It\x92s \x93" "open\"\r\n";
    static const uint8_t overlay[] =
        "greeting \"The road beyond the north gate leads through the forest to the village.\"\n"
        "FAREWELL \"Safe travels.\"\n";
    static const uint8_t malformed[] = "BAD \"unterminated";
    struct rvn_locale locale = {0}, repeat = {0};
    rvn_locale_init(&locale);
    rvn_locale_init(&repeat);
    CHECK(rvn_locale_load_mem(&locale, english_def, sizeof english_def - 1) == 0);
    CHECK(rvn_locale_count(&locale) == 3);
    check_locale_value(&locale, "Greeting", "Welcome to the village. Follow the road to the north gate.");
    check_locale_value(&locale, "escapes", "First\n\"second\"\\third");
    check_locale_value(&locale, "cp1252", "It\x92s \x93" "open");
    CHECK(rvn_locale_load_mem(&repeat, english_def, sizeof english_def - 1) == 0);
    CHECK(rvn_locale_digest(&locale) == rvn_locale_digest(&repeat));
    rvn_locale_free(&repeat);

    CHECK(rvn_locale_load_mem(&locale, overlay, sizeof overlay - 1) == 0);
    CHECK(rvn_locale_count(&locale) == 4);
    check_locale_value(&locale, "GREETING",
                       "The road beyond the north gate leads through the forest to the village.");
    check_locale_value(&locale, "farewell", "Safe travels.");
    const uint64_t overlay_digest = rvn_locale_digest(&locale);
    CHECK(rvn_locale_load_mem(&locale, malformed, sizeof malformed - 1) == -1);
    CHECK(rvn_locale_count(&locale) == 4);
    CHECK(rvn_locale_digest(&locale) == overlay_digest);

    struct rvn_ui_font font = {0};
    rvn_ui_font_init(&font);
    CHECK(rvn_ui_font_init_builtin(&font) == 0);
    const char *text = rvn_locale_get(&locale, "GREETING");
    uint32_t text_h = 0, repeat_h = 0;
    CHECK(text != NULL);
    CHECK(rvn_ui_draw_text_wrapped(&fb1, &font, 12, 12, 120, 240, 230, 180, text, &text_h) == 0);
    CHECK(text_h > font.line_height);
    CHECK(rvn_ui_draw_text_wrapped(&fb2, &font, 12, 12, 120, 240, 230, 180, text, &repeat_h) == 0);
    CHECK(repeat_h == text_h);
    CHECK(rvn_frame_hash(&fb1) == rvn_frame_hash(&fb2));

    const struct rvn_ui_font_spec winfonts[] = {
        { .win_face = "Arial", .win_size = 12, .is_winfont = 1 },
        { .win_face = "Arial", .win_size = 20, .is_winfont = 1 },
        { .win_face = "Arial", .win_size = 20, .is_winfont = 1, .bold = 1 },
        { .win_face = "Times New Roman", .win_size = 20, .is_winfont = 1, .italics = 1 },
    };
    const char sample[] = "Ahkuilon";
    struct rvn_ui_font winfont;
    uint32_t heights[4], advances[4];
    uint64_t hashes[4];
    rvn_ui_font_init(&winfont);
    for (size_t i = 0; i < sizeof winfonts / sizeof winfonts[0]; ++i) {
        CHECK(rvn_ui_font_load_spec(&winfont, NULL, &winfonts[i]) == 0);
        rvn_ui_measure_text(&winfont, sample, &advances[i], &heights[i]);
        memset(fb2.px, 0, (size_t)fb2.w * fb2.h * 4);
        CHECK(rvn_ui_draw_text(&fb2, &winfont, 12, 12, 240, 230, 180, sample) == 0);
        hashes[i] = rvn_frame_hash(&fb2);
        for (size_t j = 0; j < i; ++j)
            CHECK(hashes[i] != hashes[j]);
    }
    CHECK(heights[1] > heights[0]);
    CHECK(advances[2] > advances[1]);
    CHECK(rvn_ui_font_load_spec(&winfont, NULL, &winfonts[1]) == 0);
    memset(fb2.px, 0, (size_t)fb2.w * fb2.h * 4);
    CHECK(rvn_ui_draw_text(&fb2, &winfont, 12, 12, 240, 230, 180, "AHKUILON") == 0);
    CHECK(rvn_frame_hash(&fb2) != hashes[1]);

    struct rvn_ui_font_spec ce_spec = winfonts[1];
    ce_spec.char_extra = 4;
    uint32_t ce_w = 0, ce_h = 0;
    CHECK(rvn_ui_font_load_spec_style(&winfont, NULL, &ce_spec, RVN_UI_FONT_NORMAL) == 0);
    rvn_ui_measure_text(&winfont, sample, &ce_w, &ce_h);
    CHECK(ce_w == advances[1] + (uint32_t)((strlen(sample) - 1u) * 4u));

    struct rvn_ui_font_spec dm_spec = winfonts[1];
    CHECK(rvn_ui_draw_rect(&fb2, 0, 0, (int32_t)fb2.w, (int32_t)fb2.h, 20, 20, 20, 255) == 0);
    const uint64_t h_bg = rvn_frame_hash(&fb2);
    CHECK(rvn_ui_font_load_spec(&winfont, NULL, &dm_spec) == 0);
    CHECK(rvn_ui_draw_text(&fb2, &winfont, 12, 12, 240, 230, 180, sample) == 0);
    const uint64_t h_norm = rvn_frame_hash(&fb2);

    CHECK(rvn_ui_draw_rect(&fb2, 0, 0, (int32_t)fb2.w, (int32_t)fb2.h, 20, 20, 20, 255) == 0);
    dm_spec.draw_mode = RVN_UI_DM_TRANSLUCENT;
    CHECK(rvn_ui_font_load_spec(&winfont, NULL, &dm_spec) == 0);
    CHECK(rvn_ui_draw_text(&fb2, &winfont, 12, 12, 240, 230, 180, sample) == 0);
    const uint64_t h_translucent = rvn_frame_hash(&fb2);
    CHECK(h_translucent != h_norm && h_translucent != h_bg);

    CHECK(rvn_ui_draw_rect(&fb2, 0, 0, (int32_t)fb2.w, (int32_t)fb2.h, 20, 20, 20, 255) == 0);
    dm_spec.draw_mode = RVN_UI_DM_NODRAW;
    CHECK(rvn_ui_font_load_spec(&winfont, NULL, &dm_spec) == 0);
    CHECK(rvn_ui_draw_text(&fb2, &winfont, 12, 12, 240, 230, 180, sample) == 0);
    CHECK(rvn_frame_hash(&fb2) == h_bg);

    CHECK(rvn_ui_draw_rect(&fb2, 0, 0, (int32_t)fb2.w, (int32_t)fb2.h, 180, 180, 180, 255) == 0);
    dm_spec.draw_mode = RVN_UI_DM_ALPHALIGHTEN;
    CHECK(rvn_ui_font_load_spec(&winfont, NULL, &dm_spec) == 0);
    CHECK(rvn_ui_draw_text(&fb2, &winfont, 12, 12, 255, 40, 40, sample) == 0);
    int lightened = 0;
    for (size_t i = 0; i < (size_t)fb2.w * fb2.h; ++i) {
        const uint8_t *pixel = fb2.px + i * 4;
        CHECK(pixel[0] >= 180u && pixel[1] == 180u && pixel[2] == 180u);
        lightened |= pixel[0] > 180u;
    }
    CHECK(lightened);

    dm_spec.draw_mode = 0x1u;
    CHECK(rvn_ui_font_load_spec(&winfont, NULL, &dm_spec) == -1);

    struct rvn_ui_font_spec tint_spec = {
        .win_face = "Arial", .win_size = 16, .is_winfont = 1,
        .has_color = 1, .r = 255, .g = 255, .b = 255,
        .has_gcolor = 1, .gr = 0, .gg = 200, .gb = 255,
        .has_scolor = 1, .sr = 255, .sg = 255, .sb = 0,
    };
    const enum rvn_ui_font_style styles[3] = {
        RVN_UI_FONT_NORMAL, RVN_UI_FONT_GLOW, RVN_UI_FONT_SELECT,
    };
    uint64_t tint_hashes[3];
    for (size_t i = 0; i < sizeof styles / sizeof styles[0]; ++i) {
        memset(fb2.px, 0, (size_t)fb2.w * fb2.h * 4);
        CHECK(rvn_ui_font_load_spec_style(&winfont, NULL, &tint_spec, styles[i]) == 0);
        uint32_t th = 0;
        CHECK(rvn_ui_draw_text_wrapped(&fb2, &winfont, 12, 12, 160,
                                       255, 255, 255, "Style", &th) == 0 && th > 0);
        tint_hashes[i] = rvn_frame_hash(&fb2);
        for (size_t j = 0; j < i; ++j)
            CHECK(tint_hashes[i] != tint_hashes[j]);
    }
    rvn_ui_font_free(&winfont);

    struct rvn_present *p = NULL;
    char err[256] = {0};
    CHECK(rvn_present_init(&p, NULL, RVN_BACKEND_AUTO, 0, err, sizeof err) == 0);
    CHECK(rvn_present_backend(p) == RVN_BACKEND_NULL);
    CHECK(rvn_present_frame(p, &fb1) == 0);
    CHECK(rvn_present_frames(p) == 1);
    rvn_present_shutdown(&p);

    struct rvn_app_settings cfg = {0};
    rvn_app_settings_defaults(&cfg);
    CHECK(rvn_platform_boot(&cfg, 1, err, sizeof err) == 0);
    const uint64_t h_pre = rvn_frame_hash(&fb1);
    if (rvn_platform_window()) {
        err[0] = '\0';
        if (rvn_present_init(&p, rvn_platform_window(), RVN_BACKEND_GLES2, 0,
                             err, sizeof err) == 0) {
            CHECK(rvn_present_frame(p, &fb1) == 0);
            CHECK(rvn_present_frames(p) == 1);
            CHECK(rvn_frame_hash(&fb1) == h_pre);
            rvn_present_shutdown(&p);
        } else {
            CHECK(err[0] != '\0');
            rvn_platform_window_drop_gl();
        }
    }
    if (rvn_platform_window()) {
        CHECK(rvn_present_init(&p, rvn_platform_window(), RVN_BACKEND_SW, 0,
                               err, sizeof err) == 0);
        CHECK(rvn_present_backend(p) == RVN_BACKEND_SW);
        CHECK(rvn_present_frame(p, &fb1) == 0);
        CHECK(rvn_present_frames(p) == 1);
        CHECK(rvn_frame_hash(&fb1) == h_pre);
        rvn_present_shutdown(&p);
    }

    rvn_platform_shutdown();
    rvn_frame_free(&fb1);
    rvn_frame_free(&fb2);
    rvn_ui_font_free(&font);
    rvn_locale_free(&locale);
}

static void owner_gate(const char *root)
{
    struct rvn_vfs res_vfs = {0}, mod_vfs = {0};
    struct rvn_locale loc;
    struct rvn_ui_font font;
    struct rvn_ui_font_spec specs[32];
    uint32_t fcount = 0, bm_cnt = 0, win_cnt = 0, styled_cnt = 0;
    struct rvn_frame fb1 = {0}, fb2 = {0};
    struct rvn_scene scene = {0};
    const char *const keys[] = {"LOADMSG", "QUITGAMEYN", "PDMESSAGE", "I1LOC00", "I1TEN00"};
    const struct rvn_world_light light =
        { .radius = 120, .r = 255, .g = 200, .b = 140, .intensity = 220 };

    CHECK(rvn_vfs_mount_zip_under(&res_vfs, root, "resources.rvr") == RVN_VFS_OK);
    CHECK(rvn_vfs_mount_zip_under(&mod_vfs, root, "Modules/Ahkuilon.rvm") == RVN_VFS_OK);
    rvn_locale_init(&loc);
    CHECK(rvn_locale_load_vfs(&loc, &res_vfs, "english.def") == 0);
    CHECK(rvn_locale_count(&loc) >= 1100);
    CHECK(rvn_locale_load_vfs(&loc, &mod_vfs, "english.def") == 0);
    CHECK(rvn_locale_count(&loc) >= 3500);
    for (size_t i = 0; i < sizeof keys / sizeof *keys; ++i) {
        const char *value = rvn_locale_get(&loc, keys[i]);
        CHECK(value != NULL && *value != '\0');
    }

    rvn_ui_font_init(&font);
    CHECK(rvn_ui_parse_font_catalog(&res_vfs, "font.def", specs, 32, &fcount) == 0);
    CHECK(fcount == 12);
    for (uint32_t i = 0; i < fcount; ++i) {
        win_cnt += specs[i].is_winfont != 0;
        bm_cnt += specs[i].is_winfont == 0;
        CHECK(rvn_ui_font_load_spec(&font, &res_vfs, &specs[i]) == 0);
        if (specs[i].shadow_dat[0] && specs[i].glow_dat[0] && specs[i].select_dat[0]) {
            ++styled_cnt;
            CHECK(rvn_ui_font_load_spec_style(&font, &res_vfs, &specs[i], RVN_UI_FONT_SHADOW) == 0);
            CHECK(rvn_ui_font_load_spec_style(&font, &res_vfs, &specs[i], RVN_UI_FONT_GLOW) == 0);
            CHECK(rvn_ui_font_load_spec_style(&font, &res_vfs, &specs[i], RVN_UI_FONT_SELECT) == 0);
        }
    }
    CHECK(styled_cnt >= 2);
    CHECK(bm_cnt == 5 && win_cnt == 7);
    CHECK(strcmp(specs[0].name, "System") == 0);
    CHECK(rvn_ui_font_load_spec(&font, &res_vfs, &specs[0]) == 0);

    CHECK(rvn_frame_alloc(&fb1, 640, 480) == 0);
    CHECK(rvn_frame_alloc(&fb2, 640, 480) == 0);
    CHECK(rvn_scene_init(&scene, 640, 480, RVN_SCENE_PATTERN_WORLD) == 0);
    scene.world = (struct rvn_world_view){
        .lights = &light, .light_count = 1,
        .ambient_enable = 1, .ambient_r = 40, .ambient_g = 40, .ambient_b = 60,
        .fade_r = 10, .fade_g = 12, .fade_b = 20, .fade_alpha = 64,
    };
    compose_pair(&scene, &fb1, &fb2);
    struct rvn_frame *const frames[] = {&fb1, &fb2};
    for (size_t i = 0; i < sizeof frames / sizeof *frames; ++i) {
        uint32_t pd_h = 0, ten_h = 0;
        CHECK(rvn_ui_draw_rect(frames[i], 24, 24, 460, 220, 12, 14, 18, 200) == 0);
        CHECK(rvn_ui_draw_text_wrapped(frames[i], &font, 39, 39, 430, 240, 230, 180,
                                       rvn_locale_get(&loc, "PDMESSAGE"), &pd_h) == 0);
        CHECK(rvn_ui_draw_text_wrapped(frames[i], &font, 39, 47 + (int32_t)pd_h,
                                       430, 240, 230, 180,
                                       rvn_locale_get(&loc, "I1TEN00"), &ten_h) == 0);
        CHECK(pd_h > 0 && ten_h > 0);
    }
    CHECK(rvn_frame_hash(&fb1) == rvn_frame_hash(&fb2));

    rvn_frame_free(&fb1);
    rvn_frame_free(&fb2);
    rvn_ui_font_free(&font);
    rvn_locale_free(&loc);
    rvn_vfs_destroy(&mod_vfs);
    rvn_vfs_destroy(&res_vfs);
}

int main(int argc, char **argv)
{
    const char *root = argc > 1 ? argv[1] : getenv("RVN_OWNER_DIR");
    synthetic_gate();
    if (root && *root)
        owner_gate(root);
    return EXIT_SUCCESS;
}
