/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700

#include "app_runtime.h"
#include "core/core.h"
#include "editor/editor.h"
#include "input/input.h"

#include <SDL_keycode.h>

#include <errno.h>
#include <ftw.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
        return -1; \
    } \
} while (0)

enum {
    WIDTH = 632, HEIGHT = 472, GRID = 32, ACTORS = 3,
    SPAWN = GRID / 2 * RVN_WALK_CELL_SIZE
};

#ifndef RVN_TEST_TMP_DIR
#define RVN_TEST_TMP_DIR "."
#endif
static char temp_root[] = RVN_TEST_TMP_DIR "/runtime-live-XXXXXX";

struct fixture {
    struct rvn_app_runtime *rt;
    struct rvn_walkmap walkmap;
    struct rvn_world world;
    struct rvn_catalog catalog;
    struct rvn_char_catalog chars;
    struct rvn_combatant actors[ACTORS];
    struct rvn_nav_actor nav;
    struct rvn_frame frame;
    struct rvn_ui_font font;
    struct rvn_rng rng;
    char modules[sizeof temp_root + sizeof "/Modules"];
    char rvm_path[sizeof temp_root + sizeof "/Modules/Endless.rvm"];
    char save_path[sizeof temp_root + sizeof "/quick.sav"];
    char retry_hc_dir[sizeof temp_root + sizeof "/retry_hc"];
    uint64_t man_digest, van_digest, end_digest;
};

static int remove_entry(const char *path, const struct stat *st, int type,
                        struct FTW *info)
{
    (void)st;
    (void)type;
    (void)info;
    return remove(path);
}

static int check_foreign_slot_journal(struct fixture *f, const char *journal)
{
    enum {
        SNAP_NAME_OFFSET = 8, NAME_SIZE = 256,
        BACKUP_NAME_OFFSET = SNAP_NAME_OFFSET + 3 * NAME_SIZE,
        DIGEST_OFFSET = SNAP_NAME_OFFSET + 4 * NAME_SIZE,
        RECORD_SIZE = DIGEST_OFFSET + 8
    };
    char keep_dir[sizeof temp_root + sizeof "/keep_dir"];
    char marker[sizeof keep_dir + sizeof "/marker"];
    snprintf(keep_dir, sizeof keep_dir, "%s/keep_dir", temp_root);
    snprintf(marker, sizeof marker, "%s/marker", keep_dir);
    CHECK(mkdir(keep_dir, 0700) == 0);
    FILE *file = fopen(marker, "wb");
    CHECK(file);
    CHECK(fclose(file) == 0);

    /* RVNT stores the flags and checksum in native byte order. */
    uint8_t record[RECORD_SIZE] = {0};
    const uint32_t flags = 1u << 2;
    memcpy(record, "RVNT", 4);
    memcpy(record + 4, &flags, sizeof flags);
    memcpy(record + SNAP_NAME_OFFSET, "quick.sav.tmp.Abc123", sizeof "quick.sav.tmp.Abc123");
    memcpy(record + BACKUP_NAME_OFFSET, "keep_dir", sizeof "keep_dir");
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_bytes(&hash, record, DIGEST_OFFSET);
    const uint64_t digest = rvn_hash_digest(&hash);
    memcpy(record + DIGEST_OFFSET, &digest, sizeof digest);
    file = fopen(journal, "wb");
    CHECK(file);
    const size_t written = fwrite(record, 1, sizeof record, file);
    CHECK(fclose(file) == 0 && written == sizeof record);
    CHECK(rvn_app_runtime_quick_load(f->rt, NULL, NULL, NULL,
                                    f->actors, ACTORS, &f->nav, f->save_path) == -1);
    CHECK(unlink(marker) == 0 && rmdir(keep_dir) == 0 && unlink(journal) == 0);
    return 0;
}

static int check_vanilla_save_load(struct fixture *f)
{
    char tmp[sizeof f->save_path + sizeof ".tmp"];
    char roster_tmp[sizeof f->save_path + sizeof ".roster.tmp"];
    char journal[sizeof f->save_path + sizeof ".txn"];
    struct stat status;
    snprintf(tmp, sizeof tmp, "%s.tmp", f->save_path);
    snprintf(roster_tmp, sizeof roster_tmp, "%s.roster.tmp", f->save_path);
    CHECK(symlink(roster_tmp, tmp) == 0);
    FILE *file = fopen(roster_tmp, "wb");
    CHECK(file);
    int marker_written = fputc('R', file);
    CHECK(fclose(file) == 0 && marker_written == 'R');

    /* Write an out-of-range roster index with the normal on-disk checksum. */
    f->actors[0].char_idx = 999999;
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &f->nav, f->save_path) == 0);
    f->actors[0].char_idx = 0;
    CHECK(lstat(tmp, &status) == 0 && S_ISLNK(status.st_mode));
    CHECK(lstat(roster_tmp, &status) == 0 && S_ISREG(status.st_mode) && status.st_size == 1);
    file = fopen(tmp, "rb");
    CHECK(file);
    int marker = fgetc(file);
    CHECK(fclose(file) == 0 && marker == 'R');
    CHECK(unlink(tmp) == 0 && unlink(roster_tmp) == 0);

    snprintf(journal, sizeof journal, "%s.txn", f->save_path);
    file = fopen(journal, "wb");
    CHECK(file);
    const size_t journal_written = fwrite("BAD", 1, 3, file);
    CHECK(fclose(file) == 0 && journal_written == 3);
    CHECK(lstat(journal, &status) == 0 && S_ISREG(status.st_mode));
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &f->nav, f->save_path) == -1);
    struct stat after_save;
    CHECK(lstat(journal, &after_save) == 0 && after_save.st_dev == status.st_dev &&
          after_save.st_ino == status.st_ino && after_save.st_size == 3);
    file = fopen(journal, "rb");
    CHECK(file);
    char journal_bytes[3];
    const size_t journal_read = fread(journal_bytes, 1, sizeof journal_bytes, file);
    CHECK(fclose(file) == 0 && journal_read == sizeof journal_bytes &&
          memcmp(journal_bytes, "BAD", sizeof journal_bytes) == 0);
    CHECK(rvn_app_runtime_quick_load(f->rt, NULL, NULL, NULL,
                                    f->actors, ACTORS, &f->nav, f->save_path) == -1);
    CHECK(remove(journal) == 0);
    CHECK(check_foreign_slot_journal(f, journal) == 0);
    CHECK(rvn_app_runtime_quick_load(f->rt, NULL, NULL, NULL,
                                    f->actors, ACTORS, &f->nav, f->save_path) == 0);
    CHECK(f->rt->has_saved_roster && f->rt->saved_roster[0].char_idx == 999999 &&
          f->actors[0].char_idx == 0);
    return 0;
}

static int check_cast_input(void)
{
    enum rvn_action act = RVN_ACT_NONE;
    struct rvn_cmd cmd;
    CHECK(rvn_action_parse("cast", &act) == 0 && act == RVN_ACT_CAST);
    CHECK(strcmp(rvn_action_name(RVN_ACT_CAST), "cast") == 0);

    rvn_input_init();
    rvn_input_set_context(RVN_CTX_GAMEPLAY);
    rvn_input_begin_tick(1);
    const int event_result = rvn_input_event(
        &(struct rvn_in_event){ RVN_DEV_KB, 1, SDLK_c, 1, 0, 0, 0 });
    const int taken = rvn_input_take(0, &cmd);
    rvn_input_shutdown();
    CHECK(event_result == 0);
    CHECK(taken == 1 && cmd.action == RVN_ACT_CAST);
    return 0;
}

static int check_pack(struct fixture *f)
{
    char diag[RVN_ENDLESS_DIAG_CAP] = {0};
    uint64_t pool_hash = 0, v_pool = 0, v_man = 0;
    struct rvn_endless_gate_result gate = {0};

    snprintf(f->modules, sizeof f->modules, "%s/Modules", temp_root);
    snprintf(f->rvm_path, sizeof f->rvm_path, "%s/Modules/Endless.rvm", temp_root);
    CHECK(mkdir(f->modules, 0700) == 0);
    enum rvn_editor_err result = rvn_editor_build_endless_rvm(
        f->rvm_path, &pool_hash, &f->man_digest, diag, sizeof diag);
    if (result != RVN_EDITOR_OK)
        fprintf(stderr, "Endless module build: %s\n", diag);
    CHECK(result == RVN_EDITOR_OK && pool_hash != 0 && f->man_digest != 0);
    result = rvn_editor_validate_endless_pack(f->rvm_path, &v_pool, &v_man,
                                              diag, sizeof diag);
    if (result != RVN_EDITOR_OK)
        fprintf(stderr, "Endless module validation: %s\n", diag);
    CHECK(result == RVN_EDITOR_OK && v_pool == pool_hash && v_man == f->man_digest);
    CHECK(rvn_endless_gate_check(1, f->rvm_path, &gate) == RVN_ENDLESS_OK &&
          gate.active == 1);
    CHECK(rvn_endless_gate_check(0, f->rvm_path, &gate) == RVN_ENDLESS_ERR_DISABLED &&
          gate.active == 0);
    return 0;
}

static void reset_actors(struct fixture *f)
{
    struct rvn_combat_rules rules;
    rvn_combat_rules_defaults(&rules);
    rvn_rng_seed(&f->rng, UINT64_C(1));
    for (unsigned i = 0; i < ACTORS; ++i) {
        struct rvn_combatant *actor = &f->actors[i];
        rvn_combatant_init(actor, &rules, &f->chars, i ? "Target" : "Locke", 1, i == 0);
        actor->x = SPAWN + (int32_t)i * 32;
        actor->y = SPAWN;
        actor->hp = actor->max_hp = 1000;
    }
}

static int init_fixture(struct fixture *f)
{
    uint8_t cells[GRID * GRID];
    memset(cells, 1, sizeof cells);
    CHECK(rvn_walkmap_stamp_grid(&f->walkmap, 0, 0, -1, 0, 0, 0,
                                 cells, GRID, GRID) == RVN_WALK_OK);
    CHECK(rvn_nav_spawn(&f->nav, &f->walkmap, 0, SPAWN, SPAWN, 0, 0) == RVN_WALK_OK);
    f->world.entities = calloc(ACTORS - 1, sizeof *f->world.entities);
    f->catalog.types = calloc(1, sizeof *f->catalog.types);
    CHECK(f->world.entities && f->catalog.types);
    f->world.entity_count = ACTORS - 1;
    f->catalog.type_count = 1;
    f->catalog.types[0] = (struct rvn_catalog_type){
        .type_id = 1, .class_name = "CHARACTER", .name = "Target"
    };
    reset_actors(f);
    for (unsigned i = 0; i < ACTORS - 1; ++i) {
        f->world.entities[i] = (struct rvn_world_entity){
            .type_id = 1, .x = f->actors[i + 1].x, .y = f->actors[i + 1].y
        };
    }
    CHECK(rvn_frame_alloc(&f->frame, WIDTH, HEIGHT) == 0);
    CHECK(rvn_ui_font_init_builtin(&f->font) == 0);
    return 0;
}

static int init_world(struct fixture *f, char *diag, size_t cap)
{
    return rvn_app_runtime_init_world(f->rt, &f->world, &f->walkmap, &f->catalog,
                                      &f->chars, &f->nav, 0, diag, cap);
}

static int press(struct fixture *f, uint8_t action, int16_t value)
{
    const struct rvn_cmd cmd = {
        .kind = RVN_DEV_PAD, .edge = RVN_EDGE_PRESS, .action = action, .value = value
    };
    return rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, ACTORS, &f->nav, &f->rng);
}

static void tick(struct fixture *f, uint64_t index)
{
    rvn_app_runtime_tick(f->rt, index, &f->walkmap, f->actors, ACTORS, &f->chars,
                         &f->nav, &f->rng);
}

static int check_menus(struct fixture *f)
{
    static const enum rvn_screen_id subscreens[] = {
        RVN_SCREEN_ENDLESS_ALTAR, RVN_SCREEN_ENDLESS_STASH, RVN_SCREEN_ENDLESS_MASTERY,
        RVN_SCREEN_ENDLESS_CHALLENGE, RVN_SCREEN_ENDLESS_FALLEN
    };
    struct rvn_screen_mgr *screen = &f->rt->screen;
    CHECK(rvn_screen_current(screen) == RVN_SCREEN_MAIN_MENU);
    CHECK(rvn_app_runtime_menu_blocks_gameplay(f->rt));
    CHECK(rvn_screen_push(screen, RVN_SCREEN_ENDLESS_SETUP) == 0);
    CHECK(rvn_screen_current(screen) == RVN_SCREEN_ENDLESS_SETUP);
    for (unsigned i = 0; i < 3; ++i)
        CHECK(press(f, RVN_ACT_MOVE_Y, RVN_NAV_AXIS_MAX) == 1);
    for (size_t i = 0; i < sizeof subscreens / sizeof *subscreens; ++i) {
        CHECK(press(f, RVN_ACT_MOVE_Y, RVN_NAV_AXIS_MAX) == 1);
        CHECK(press(f, RVN_ACT_MENU_CONFIRM, 1) == 1);
        CHECK(rvn_screen_current(screen) == subscreens[i]);
        CHECK(press(f, RVN_ACT_PAUSE, 1) == 1);
        CHECK(rvn_screen_current(screen) == RVN_SCREEN_ENDLESS_SETUP);
    }
    CHECK(press(f, RVN_ACT_PAUSE, 1) == 1);
    CHECK(rvn_screen_current(screen) == RVN_SCREEN_MAIN_MENU);

    struct rvn_screen_item first;
    CHECK(rvn_screen_items(screen, &first, 1) > 0);
    const int32_t x = first.rect.x + first.rect.w / 2;
    const int32_t y = first.rect.y + first.rect.h / 2;
    const uint32_t transitions = screen->transitions;
    CHECK(rvn_app_runtime_handle_pointer(f->rt, x * 32768 / WIDTH, y * 32768 / HEIGHT,
                                         RVN_DEV_TOUCH, 0) == 1);
    CHECK(rvn_screen_current(screen) == RVN_SCREEN_MAIN_MENU &&
          screen->transitions == transitions);
    CHECK(rvn_app_runtime_handle_pointer(f->rt, x * 32768 / WIDTH, y * 32768 / HEIGHT,
                                         RVN_DEV_TOUCH, 1) == 1);
    CHECK(rvn_screen_current(screen) == RVN_SCREEN_NEW_GAME &&
          screen->transitions == transitions + 1);
    CHECK(press(f, RVN_ACT_MENU_CONFIRM, 1) == 1);
    CHECK(rvn_screen_current(screen) == RVN_SCREEN_LOADING);
    CHECK(press(f, RVN_ACT_MENU_CONFIRM, 1) == 1);
    CHECK(rvn_screen_current(screen) == RVN_SCREEN_GAMEPLAY);
    CHECK(!rvn_app_runtime_menu_blocks_gameplay(f->rt));
    CHECK(rvn_app_runtime_handle_pointer(f->rt, 16384, 16384, RVN_DEV_TOUCH, 1) == 0);
    return 0;
}

static uint64_t clear_frame(struct fixture *f)
{
    memset(f->frame.px, 0, (size_t)WIDTH * HEIGHT * 4);
    return rvn_frame_hash(&f->frame);
}

static int check_intro_movie(struct fixture *f)
{
    /* Two 8x8 SMK2 frames from the synthetic fixture in test_smk.c. */
    static const uint8_t movie[155] = {
        'S', 'M', 'K', '2',
        [4] = 8, [8] = 8, [12] = 2,
        [16] = 67,
        [20] = 2, [0x18] = 16, [0x34] = 1,
        [0x48] = 0x22, 0x56, 0, 0x60,
        [104] = 32, [108] = 8,
        [112] = 0x03, 0x01,
        [115] = 2, 63, 0, 32, 0xFF, 0xFE, 0, 0,
        [123] = 20,
        [127] = 0x10, 0x01, 0x20, 0x02, 0x30, 0x03, 0x40, 0x04,
                0x50, 0x05, 0x60, 0x06, 0x70, 0x07, 0x80, 0x08,
        [147] = 2, 0, 63, 0, 0xFF, 0xFE, 0, 0
    };
    char movie_path[sizeof temp_root + sizeof "/intro.smk"];
    snprintf(movie_path, sizeof movie_path, "%s/intro.smk", temp_root);
    FILE *file = fopen(movie_path, "wb");
    CHECK(file);
    const size_t written = fwrite(movie, 1, sizeof movie, file);
    const int closed = fclose(file);
    CHECK(written == sizeof movie && closed == 0);

    const struct rvn_app_live_cfg cfg = { .movie_path = movie_path, .tick_rate_hz = 30 };
    char diag[RVN_ENDLESS_DIAG_CAP] = {0};
    for (unsigned skip = 0; skip < 2; ++skip) {
        rvn_app_runtime_destroy(f->rt);
        f->rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
        CHECK(f->rt);
        CHECK(init_world(f, diag, sizeof diag) == 0);
        CHECK(rvn_screen_current(&f->rt->screen) == RVN_SCREEN_STARTUP);
        CHECK(f->rt->movie != NULL && f->rt->movie_active_intro == 1);

        if (skip) {
            CHECK(press(f, RVN_ACT_MENU_CONFIRM, 1) == 1);
        } else {
            const uint64_t blank = clear_frame(f);
            rvn_app_runtime_draw_ui(f->rt, &f->frame, &f->font, WIDTH, HEIGHT);
            const uint64_t first = rvn_frame_hash(&f->frame);
            CHECK(first != blank);
            CHECK(f->frame.px[0] == 255 && f->frame.px[1] == 0);

            for (uint64_t i = 1; i <= 4; ++i) {
                tick(f, i);
                CHECK(f->rt->movie != NULL);
                CHECK(rvn_screen_current(&f->rt->screen) == RVN_SCREEN_STARTUP);
                clear_frame(f);
                rvn_app_runtime_draw_ui(f->rt, &f->frame, &f->font, WIDTH, HEIGHT);
                if (i <= 2) {
                    CHECK(f->frame.px[0] == 255 && f->frame.px[1] == 0);
                } else {
                    CHECK(f->frame.px[0] == 0 && f->frame.px[1] == 255);
                    CHECK(rvn_smk_frame_index(f->rt->movie) == 2);
                }
            }
            tick(f, 5);
        }
        CHECK(f->rt->movie == NULL && f->rt->movie_rgba == NULL &&
              f->rt->movie_active_intro == 0);
        CHECK(rvn_screen_current(&f->rt->screen) == RVN_SCREEN_GAMEPLAY);
        const uint64_t blank = clear_frame(f);
        rvn_app_runtime_draw_ui(f->rt, &f->frame, &f->font, WIDTH, HEIGHT);
        CHECK(rvn_frame_hash(&f->frame) == blank);
    }
    return 0;
}

static int check_cast_hostility(struct fixture *f)
{
    static struct rvn_char_def defs[] = {
        { .groups = "player", .enemies = "monster" },
        { .groups = "town", .enemies = "" },
        { .groups = "monster", .enemies = "player" }
    };
    static const struct rvn_char_catalog chars = {
        .chars = defs, .char_count = sizeof defs / sizeof defs[0]
    };
    const struct rvn_app_live_cfg cfg = { .coop_seats = 2 };
    struct rvn_combatant actors[] = {
        { .char_idx = 0, .is_player = 1, .x = SPAWN, .y = SPAWN, .hp = 100 },
        { .char_idx = 1, .x = SPAWN + 16, .y = SPAWN, .hp = 100 },
        { .char_idx = 2, .x = SPAWN + 64, .y = SPAWN, .hp = 100 }
    };

    f->rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
    CHECK(f->rt);
    CHECK(rvn_app_runtime_init_world(f->rt, NULL, &f->walkmap, NULL, &chars,
                                     &f->nav, 0, NULL, 0) == 0);
    CHECK(f->rt->coop_active && f->rt->coop_combatants[1].char_idx < 0);
    f->rt->coop_combatants[1].x = actors[0].x;
    f->rt->coop_combatants[1].y = actors[0].y;

    struct rvn_cmd cast = {
        .kind = RVN_DEV_PAD, .edge = RVN_EDGE_PRESS, .action = RVN_ACT_CAST, .value = 1
    };
    for (uint8_t seat = 0; seat < cfg.coop_seats; ++seat) {
        const int32_t hostile_hp = actors[2].hp;
        cast.seat = seat;
        CHECK(rvn_app_runtime_handle_cmd(f->rt, &cast, actors, ACTORS, &f->nav, &f->rng) == 1);
        CHECK(actors[1].hp == 100 && actors[2].hp < hostile_hp);
    }

    CHECK(rvn_screen_push(&f->rt->screen, RVN_SCREEN_CONFIRM) == 0);
    CHECK(press(f, RVN_ACT_MENU_CONFIRM, 1) == 1);
    rvn_app_runtime_tick(f->rt, 1, &f->walkmap, actors, ACTORS, NULL, &f->nav, &f->rng);
    CHECK(f->rt->screen.should_quit && rvn_screen_current(&f->rt->screen) == RVN_SCREEN_QUIT);
    rvn_app_runtime_destroy(f->rt);
    f->rt = NULL;
    return 0;
}

static int check_coop_formation_goals(struct fixture *f)
{
    const struct rvn_app_live_cfg cfg = { .coop_seats = 2 };
    f->rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
    CHECK(f->rt);
    CHECK(rvn_app_runtime_init_world(f->rt, NULL, &f->walkmap, NULL, &f->chars,
                                     &f->nav, 0, NULL, 0) == 0);
    CHECK(f->rt->coop_active);
    struct rvn_nav_actor *nav = &f->rt->coop.seats[1].nav;
    const int32_t gx = f->nav.walker.x - 64;
    const int32_t gy = f->nav.walker.y - 32;
    uint64_t tick_index = 0;
    for (int outside = 0; outside <= 1; ++outside) {
        const int32_t x = gx + outside * 64;
        CHECK(rvn_nav_spawn(nav, &f->walkmap, f->nav.level,
                            x, gy, f->nav.walker.z, 0) == RVN_WALK_OK);
        CHECK(rvn_nav_set_goal(nav, x + 128, gy) == 0);
        rvn_app_runtime_tick(f->rt, ++tick_index, &f->walkmap, f->actors, 1,
                             &f->chars, &f->nav, NULL);
        CHECK(nav->has_goal && nav->goal_x == x + 128 && nav->goal_y == gy);
        CHECK(nav->walker.x > x && nav->walker.y == gy && nav->moving);
    }

    /* Formation-only movement must not leave a click-to-move goal behind. */
    CHECK(rvn_nav_spawn(nav, &f->walkmap, f->nav.level,
                        gx + 64, gy, f->nav.walker.z, 0) == RVN_WALK_OK);
    rvn_app_runtime_tick(f->rt, ++tick_index, &f->walkmap, f->actors, 1,
                         &f->chars, &f->nav, NULL);
    CHECK(nav->walker.x < gx + 64 && nav->moving && !nav->has_goal);
    nav->walker.x = gx;
    nav->walker.y = gy;
    rvn_app_runtime_tick(f->rt, ++tick_index, &f->walkmap, f->actors, 1,
                         &f->chars, &f->nav, NULL);
    CHECK(nav->walker.x == gx && nav->walker.y == gy);
    CHECK(!nav->has_goal && !nav->moving && nav->anim_tick == 0);

    rvn_app_runtime_destroy(f->rt);
    f->rt = NULL;
    return 0;
}

static int check_coop_attack(struct fixture *f)
{
    static struct rvn_char_def defs[] = {
        { .groups = "player", .enemies = "monster", .attack_count = 1 },
        { .groups = "monster", .enemies = "player" }
    };
    static struct rvn_char_attack attacks[] = {
        { .weapon_mask = RVN_WM_HAND, .impact_tick = 3, .next_wait_ticks = 6 }
    };
    static const struct rvn_char_catalog chars = {
        .chars = defs, .char_count = sizeof defs / sizeof defs[0],
        .attacks = attacks, .attack_count = sizeof attacks / sizeof attacks[0]
    };
    const struct rvn_app_live_cfg cfg = { .coop_seats = 2 };
    f->rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
    CHECK(f->rt);
    CHECK(rvn_app_runtime_init_world(f->rt, NULL, &f->walkmap, NULL, &chars,
                                     &f->nav, 0, NULL, 0) == 0);
    CHECK(f->rt->coop_active);

    struct rvn_combatant *attacker = &f->rt->coop_combatants[1];
    struct rvn_combatant *enemy = &f->actors[1];
    CHECK(attacker->char_idx < 0);
    f->actors[0].char_idx = 0;
    *enemy = (struct rvn_combatant){
        .char_idx = 1, .hp = 1, .max_hp = 1, .level = 1,
        .x = attacker->x - 24, .y = attacker->y, .z = attacker->z
    };
    f->rt->coop.seats[1].nav.facing = RVN_FACE_E;
    const enum rvn_combat_state leader_state = f->actors[0].state;
    struct rvn_cmd attack = {
        .kind = RVN_DEV_PAD, .seat = 1, .edge = RVN_EDGE_PRESS, .action = RVN_ACT_ATTACK
    };
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &attack, f->actors, 2, &f->nav, NULL) == 1);
    CHECK(attacker->state == RVN_COMBAT_WINDUP && attacker->facing == RVN_FACE_NW);
    CHECK(f->actors[0].state == leader_state);
    attack.edge = RVN_EDGE_RELEASE;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &attack, f->actors, 2, &f->nav, NULL) == 1);

    for (uint64_t t = 1; t <= 6; ++t)
        rvn_app_runtime_tick(f->rt, t, &f->walkmap, f->actors, 2, &chars, NULL, NULL);
    CHECK(attacker->hits_landed == 1 && attacker->state == RVN_COMBAT_IDLE);
    CHECK(enemy->hp == 0 && enemy->state == RVN_COMBAT_DEAD);
    CHECK(f->rt->prev_combatant_count == 2 && f->rt->prev_combatant_hp[1] == 0);
    CHECK(f->rt->coop.seats[1].stamina == attacker->stamina);
    CHECK(f->actors[0].state == leader_state);

    rvn_app_runtime_destroy(f->rt);
    f->rt = NULL;
    reset_actors(f);
    return 0;
}

static int check_vanilla(struct fixture *f)
{
    const struct rvn_app_live_cfg cfg = {
        .endless_on = 0, .coop_seats = 1, .enable_menu = 1,
        .initial_screen = RVN_SCREEN_MAIN_MENU
    };
    char diag[RVN_ENDLESS_DIAG_CAP] = {0};
    f->rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
    CHECK(f->rt);
    CHECK(init_world(f, diag, sizeof diag) == 0);
    CHECK(f->rt->endless_ready == 0 && f->rt->coop_active == 0);

    const uint64_t blank = clear_frame(f);
    rvn_app_runtime_draw_ui(f->rt, &f->frame, &f->font, WIDTH, HEIGHT);
    CHECK(rvn_frame_hash(&f->frame) != blank);
    CHECK(check_menus(f) == 0);

    CHECK(press(f, RVN_ACT_ATTACK, 1) == 0);
    f->actors[1].x = SPAWN + 32;
    const int32_t hp = f->actors[1].hp;
    CHECK(press(f, RVN_ACT_CAST, 1) == 1);
    CHECK(f->actors[1].hp < hp && f->rt->seat_spell_cooldown[0] >= 11);
    const uint32_t cooldown = f->rt->seat_spell_cooldown[0];
    uint64_t index = 0;
    for (; index < 10; ++index)
        tick(f, index + 1);
    CHECK(f->rt->seat_spell_cooldown[0] == cooldown - 10);
    CHECK(!f->rt->cfg.endless_on && !f->rt->endless_ready && !f->rt->total_procs);

    clear_frame(f);
    rvn_app_runtime_draw_ui(f->rt, &f->frame, &f->font, WIDTH, HEIGHT);
    CHECK(rvn_frame_hash(&f->frame) == blank);
    f->van_digest = rvn_app_runtime_digest(f->rt);
    CHECK(f->van_digest != 0 && f->rt->runtime_digest == f->van_digest);
    snprintf(f->save_path, sizeof f->save_path, "%s/quick.sav", temp_root);
    const struct rvn_nav_actor saved = f->nav;
    CHECK(check_vanilla_save_load(f) == 0);
    ++f->nav.walker.x;
    ++f->nav.walker.y;
    ++f->nav.walker.z;
    ++f->nav.level;
    f->nav.facing = saved.facing == RVN_FACE_NW ? RVN_FACE_N : RVN_FACE_NW;
    CHECK(rvn_app_runtime_quick_load(f->rt, NULL, NULL, NULL,
                                    f->actors, ACTORS, &f->nav, f->save_path) == 0);
    CHECK(f->nav.walker.x == saved.walker.x && f->nav.walker.y == saved.walker.y &&
          f->nav.walker.z == saved.walker.z && f->nav.level == saved.level &&
          f->nav.facing == saved.facing);
    CHECK(f->rt->runtime_digest == f->van_digest &&
          rvn_app_runtime_digest(f->rt) == f->van_digest);
    CHECK(f->rt->seat_spell_cooldown[0] == cooldown - 10);
    tick(f, ++index);
    CHECK(f->rt->seat_spell_cooldown[0] == cooldown - 11);

    while (index < cooldown)
        tick(f, ++index);
    CHECK(f->rt->seat_spell_cooldown[0] == 0);
    const int32_t target_hp = f->actors[1].hp;
    f->actors[1].x = SPAWN + 10000;
    f->actors[2].x = SPAWN + 10000;
    CHECK(press(f, RVN_ACT_CAST, 1) == 1);
    CHECK(f->rt->seat_spell_cooldown[0] > 0);
    CHECK(f->actors[1].hp == target_hp && f->rt->total_procs == 0);
    f->actors[1].x = SPAWN + 32;
    f->actors[2].x = SPAWN + 64;
    return 0;
}

static int check_menu_endless_toggle(struct fixture *f)
{
    struct rvn_app_live_cfg cfg = {
        .endless_on = 0, .endless_module_path = f->rvm_path, .data_dir = NULL,
        .enable_menu = 1, .initial_screen = RVN_SCREEN_MAIN_MENU
    };
    rvn_app_runtime_destroy(f->rt);
    f->rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
    CHECK(f->rt);

    CHECK(rvn_screen_push(&f->rt->screen, RVN_SCREEN_ENDLESS_SETUP) == 0);
    CHECK(f->rt->screen.focus[f->rt->screen.depth - 1] == 0);
    CHECK(f->rt->screen.endless_enabled == 0);
    CHECK(press(f, RVN_ACT_MENU_CONFIRM, 1) == 1);
    CHECK(f->rt->screen.endless_enabled == 1 && f->rt->endless_ready == 1 &&
          f->rt->cfg.endless_on == 1);
    CHECK(press(f, RVN_ACT_MENU_CONFIRM, 1) == 1);
    CHECK(f->rt->screen.endless_enabled == 0 && f->rt->endless_ready == 0 &&
          f->rt->cfg.endless_on == 0);

    rvn_app_runtime_destroy(f->rt);
    cfg.endless_module_path = NULL;
    f->rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
    CHECK(f->rt);
    CHECK(rvn_screen_push(&f->rt->screen, RVN_SCREEN_ENDLESS_SETUP) == 0);
    CHECK(press(f, RVN_ACT_MENU_CONFIRM, 1) == 1);
    CHECK(f->rt->screen.endless_enabled == 0 && f->rt->endless_ready == 0 &&
          f->rt->cfg.endless_on == 0);
    CHECK(rvn_screen_current(&f->rt->screen) == RVN_SCREEN_ERROR);
    return 0;
}

static int check_endless(struct fixture *f)
{
    struct rvn_nav_actor town_nav = f->nav;
    struct rvn_app_live_cfg cfg = {
        .endless_on = 1, .endless_module_path = f->rvm_path, .coop_seats = 4,
        .endless_tier = RVN_ENDLESS_TIER_HELL, .endless_players_n = 4, .abyssal_depth = 3
    };
    char diag[RVN_ENDLESS_DIAG_CAP] = {0};
    reset_actors(f);
    rvn_app_runtime_destroy(f->rt);
    f->rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
    CHECK(f->rt);
    CHECK(rvn_app_runtime_prepare_abyssal_floor(f->rt, &f->world, &f->walkmap,
                                               &f->catalog, &f->nav, diag, sizeof diag) == 0);
    CHECK(f->rt->abyssal_installed == 1);
    CHECK(f->world.sector_count == 1 && f->world.entity_count >= 3);
    CHECK(rvn_walkmap_sample(&f->walkmap, f->nav.walker.x, f->nav.walker.y) == 0);
    int found_blocked = 0;
    for (int32_t gy = 0; gy < (int32_t)RVN_EFLOOR_H && !found_blocked; ++gy) {
        for (int32_t gx = 0; gx < (int32_t)RVN_EFLOOR_W; ++gx) {
            if (f->rt->floor.cells[gy][gx] == 0) {
                CHECK(rvn_walkmap_sample(&f->walkmap, gx * RVN_WALK_CELL_SIZE,
                                         gy * RVN_WALK_CELL_SIZE) == RVN_WALK_BLOCKED);
                found_blocked = 1;
                break;
            }
        }
    }
    CHECK(found_blocked);
    CHECK(strcmp(f->world.entities[0].name, "AbyssalGuardian") == 0);

    const int result = init_world(f, diag, sizeof diag);
    if (result != 0)
        fprintf(stderr, "Endless runtime initialization: %s\n", diag);
    CHECK(result == 0);
    CHECK(f->rt->abyssal_installed == 1);
    CHECK(f->rt->endless_ready == 1 && f->rt->coop_active == 1);
    CHECK(f->rt->coop.vw == WIDTH && f->rt->coop.vh == HEIGHT);
    CHECK(f->rt->session.active_floor_depth == 3 && f->rt->tracked_npc_count > 0);
    CHECK(f->rt->session.ascension_tier == RVN_ENDLESS_TIER_HELL &&
          f->rt->session.players_n == 4 && f->rt->session.active_seat_mask == 0x0f);
    CHECK(!rvn_app_runtime_menu_blocks_gameplay(f->rt));
    for (uint64_t i = 1; i <= 6; ++i)
        tick(f, i);
    CHECK(f->rt->prev_combatant_hp != NULL && f->rt->prev_combatant_count == ACTORS);
    CHECK(f->rt->prev_combatant_hp[1] == f->actors[1].hp);
    CHECK(f->rt->session.sim_tick == 6 && f->rt->coop.tick == 6);

    const int32_t before_hp = f->actors[1].hp;
    const uint64_t xp = f->rt->hero[0].xp;
    const uint64_t procs = f->rt->total_procs;
    CHECK(press(f, RVN_ACT_ATTACK, 1) == 0);
    CHECK(f->rt->hero[0].xp == xp && f->rt->total_procs == procs);
    f->actors[2].hp = 0;
    f->actors[0].hits_landed = 1;
    f->actors[0].combo_step = 3;
    tick(f, 7);
    CHECK(f->actors[1].hp == before_hp);
    CHECK(f->rt->hero[0].xp > xp && f->rt->total_procs > procs);

    const uint64_t hit_xp = f->rt->hero[0].xp;
    const uint64_t hit_procs = f->rt->total_procs;
    f->actors[0].hits_landed = 2;
    tick(f, 8);
    CHECK(f->rt->hero[0].xp == hit_xp && f->rt->total_procs == hit_procs);

    f->actors[1].x = SPAWN + 10000;
    f->actors[2].x = SPAWN + 10000;
    CHECK(press(f, RVN_ACT_CAST, 1) == 1);
    CHECK(f->rt->seat_spell_cooldown[0] > 0);
    CHECK(f->rt->hero[0].xp == hit_xp && f->rt->total_procs == hit_procs);
    uint64_t index = 8;
    const uint64_t ready_tick = index + f->rt->seat_spell_cooldown[0];
    while (index < ready_tick)
        tick(f, ++index);
    CHECK(f->rt->seat_spell_cooldown[0] == 0);
    f->actors[1].x = SPAWN + 32;
    f->actors[2].x = SPAWN + 64;
    CHECK(press(f, RVN_ACT_CAST, 1) == 1);
    CHECK(f->rt->hero[0].xp > hit_xp &&
          f->rt->hero[0].xp > rvn_endless_xp_for_level(30));
    CHECK(f->rt->total_procs > hit_procs);

    CHECK(press(f, RVN_ACT_PAUSE, 1) == 1);
    CHECK(rvn_app_runtime_menu_blocks_gameplay(f->rt) == 1);
    const uint64_t sim_tick = f->rt->session.sim_tick;
    const uint64_t coop_tick = f->rt->coop.tick;
    const int32_t seat_x = f->rt->coop.seats[1].nav.walker.x;
    const int32_t seat_y = f->rt->coop.seats[1].nav.walker.y;
    const uint32_t cooldown = f->rt->seat_spell_cooldown[0];
    CHECK(cooldown > 0);
    for (uint64_t i = 1; i <= 10; ++i) {
        tick(f, index + i);
        CHECK(f->rt->session.sim_tick == sim_tick && f->rt->coop.tick == coop_tick);
        CHECK(f->rt->coop.seats[1].nav.walker.x == seat_x &&
              f->rt->coop.seats[1].nav.walker.y == seat_y);
        CHECK(f->rt->seat_spell_cooldown[0] == cooldown);
    }
    CHECK(press(f, RVN_ACT_PAUSE, 1) == 1);
    CHECK(rvn_app_runtime_menu_blocks_gameplay(f->rt) == 0);
    f->rt->coop.seats[1].nav.walker.x = f->actors[1].x;
    f->rt->coop.seats[1].nav.walker.y = f->actors[1].y;
    f->rt->coop_combatants[1].x = f->actors[1].x;
    f->rt->coop_combatants[1].y = f->actors[1].y;
    f->rt->seat_spell_cooldown[0] = 0;
    const uint64_t hero0_xp = f->rt->hero[0].xp;
    const uint64_t hero1_xp = f->rt->hero[1].xp;
    const struct rvn_cmd cast = {
        .kind = RVN_DEV_PAD, .edge = RVN_EDGE_PRESS,
        .action = RVN_ACT_CAST, .value = 1, .seat = 1
    };
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cast, f->actors, ACTORS, &f->nav, &f->rng) == 1);
    CHECK(f->rt->seat_spell_cooldown[1] > 0 && f->rt->seat_spell_cooldown[0] == 0);
    CHECK(f->rt->hero[1].xp > hero1_xp && f->rt->hero[0].xp == hero0_xp);

    f->actors[0].hp = 0;
    CHECK(press(f, RVN_ACT_CAST, 1) == 0);
    CHECK(f->rt->seat_spell_cooldown[0] == 0 && f->rt->hero[0].xp == hero0_xp);
    f->actors[0].hp = 1000;

    f->rt->seat_spell_cooldown[1] = 0;
    const uint64_t seat_xp = f->rt->hero[1].xp;
    f->rt->coop_combatants[1].hp = 0;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cast, f->actors, ACTORS, &f->nav, &f->rng) == 0);
    CHECK(f->rt->seat_spell_cooldown[1] == 0 && f->rt->hero[1].xp == seat_xp);
    f->rt->coop_combatants[1].hp = 100;

    /* Paused calls leave the next simulation tick pending. */
    tick(f, ++index);
    tick(f, ++index);
    CHECK(f->rt->session.sim_tick == sim_tick + 2 && f->rt->coop.tick == coop_tick + 2);

    struct rvn_world_sprite sprite = {
        .x = f->actors[1].x, .y = f->actors[1].y, .z = f->actors[1].z
    };
    rvn_app_runtime_apply_overlays(f->rt, &sprite, 1, f->actors, ACTORS);
    CHECK(sprite.flags & RVN_SPRITE_FLAG_TINT);

    const uint64_t blank = clear_frame(f);
    rvn_app_runtime_draw_ui(f->rt, &f->frame, &f->font, WIDTH, HEIGHT);
    const uint64_t frame_hash = rvn_frame_hash(&f->frame);
    CHECK(frame_hash != 0 && frame_hash != blank);
    CHECK(f->frame.px[((size_t)8 * WIDTH + WIDTH - 270) * 4] != 0);
    for (unsigned seat = 0; seat < 4; ++seat) {
        CHECK(f->rt->coop.seats[seat].active);
        const size_t hud = (size_t)(HEIGHT - RVN_COOP_HUD_MARGIN) * WIDTH +
                           seat * (WIDTH / 4);
        CHECK(f->frame.px[hud * 4] != 0);
    }
    f->end_digest = rvn_app_runtime_digest(f->rt);
    CHECK(f->end_digest != 0);

    /* Start at the center of the leader's walkable cell. */
    struct rvn_nav_actor *seat_nav = &f->rt->coop.seats[1].nav;
    CHECK(rvn_nav_spawn(seat_nav, &f->walkmap, f->nav.level,
                        f->nav.walker.x, f->nav.walker.y, f->nav.walker.z, 0) == RVN_WALK_OK);
    const int32_t start_x = seat_nav->walker.x;
    const int32_t start_y = seat_nav->walker.y;
    /* Put the moving seat in control of the shared camera. */
    const uint8_t owner = f->rt->coop.owner;
    f->rt->coop.owner = 1;
    CHECK(rvn_coop_world_solve_camera(&f->rt->coop) == 0);
    const int32_t start_cam_x = f->rt->coop.cam_x;
    const int32_t start_cam_y = f->rt->coop.cam_y;
    struct rvn_cmd move = {
        .kind = RVN_DEV_PAD, .edge = RVN_EDGE_PRESS,
        .action = RVN_ACT_MOVE_X, .value = RVN_NAV_AXIS_MAX, .seat = 1
    };
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &move, f->actors, ACTORS, &f->nav, &f->rng) == 1);
    for (unsigned i = 0; i < 15; ++i)
        tick(f, ++index);
    CHECK(f->rt->seat_move_x[1] == RVN_NAV_AXIS_MAX);
    const int64_t dx = (int64_t)seat_nav->walker.x - start_x;
    const int64_t dy = (int64_t)seat_nav->walker.y - start_y;
    CHECK(llabs(dx) + llabs(dy) > 4);
    const int64_t cam_dx = (int64_t)f->rt->coop.cam_x - start_cam_x;
    const int64_t cam_dy = (int64_t)f->rt->coop.cam_y - start_cam_y;
    CHECK(cam_dx * dx + cam_dy * dy > 0);
    f->rt->coop.owner = owner;
    CHECK(rvn_coop_world_solve_camera(&f->rt->coop) == 0);
    move.edge = RVN_EDGE_RELEASE;
    move.value = 0;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &move, f->actors, ACTORS, &f->nav, &f->rng) == 1);
    CHECK(f->rt->seat_move_x[1] == 0);

    char endless_save_path[sizeof temp_root + sizeof "/endless.sav"];
    snprintf(endless_save_path, sizeof endless_save_path, "%s/endless.sav", temp_root);
    f->actors[0].hp = 420;
    f->actors[0].mana = 15;
    f->actors[1].hp = 0;
    f->actors[1].state = RVN_COMBAT_DEAD;
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &f->nav, endless_save_path) == 0);
    const uint64_t saved_xp = f->rt->hero[0].xp;
    const uint32_t saved_gold = f->rt->hero[0].gold;
    const uint32_t saved_eq_id = f->rt->hero[0].eq[0].base_type_id;
    const uint32_t saved_depth = f->rt->session.active_floor_depth;
    const uint64_t saved_floor = rvn_endless_floor_digest(&f->rt->floor);
    CHECK(f->rt->hero[0].eq_valid[0] && saved_eq_id != 0);

    f->rt->hero[0].xp = 1;
    f->rt->hero[0].gold = 999999;
    f->rt->hero[0].eq[0].base_type_id = 0;
    f->rt->session.active_floor_depth = 99;
    memset(&f->rt->floor, 0, sizeof f->rt->floor);
    f->actors[0].hp = 999;
    f->actors[0].mana = 99;
    f->actors[1].hp = 999;
    f->actors[1].state = RVN_COMBAT_IDLE;
    CHECK(rvn_app_runtime_quick_load(f->rt, &f->world, &f->walkmap, &f->catalog,
                                    f->actors, ACTORS, &f->nav, endless_save_path) == 0);
    CHECK(f->actors[0].hp == 420 && f->actors[0].max_hp == 1000 &&
          f->actors[0].mana == 15 && f->actors[1].hp == 0 &&
          f->actors[1].state == RVN_COMBAT_DEAD);
    CHECK(f->rt->hero[0].xp == saved_xp && f->rt->hero[0].gold == saved_gold);
    CHECK(f->rt->hero[0].eq_valid[0] && f->rt->hero[0].eq[0].base_type_id == saved_eq_id);
    CHECK(f->rt->session.active_floor_depth == saved_depth);
    CHECK(f->rt->coop.vw == WIDTH && f->rt->coop.vh == HEIGHT);
    CHECK(rvn_endless_floor_digest(&f->rt->floor) == saved_floor);
    CHECK(f->world.level == (int32_t)saved_depth);
    CHECK(f->rt->runtime_digest == rvn_app_runtime_digest(f->rt));
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &f->nav, endless_save_path) == 0);

    char atomic_soft_path[sizeof temp_root + sizeof "/atomic_soft.sav"];
    char atomic_soft_dir[sizeof atomic_soft_path + sizeof ".endless/endless"];
    char atomic_soft_hold[sizeof atomic_soft_dir + sizeof ".hold"];
    snprintf(atomic_soft_path, sizeof atomic_soft_path, "%s/atomic_soft.sav", temp_root);
    snprintf(atomic_soft_dir, sizeof atomic_soft_dir, "%s.endless/endless", atomic_soft_path);
    snprintf(atomic_soft_hold, sizeof atomic_soft_hold, "%s.hold", atomic_soft_dir);
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &f->nav, atomic_soft_path) == 0);
    const int32_t saved_hp = f->actors[0].hp;
    const int32_t saved_roster_hp = f->actors[2].hp;
    --f->actors[0].hp;
    /* Actor 2's HP comes from the roster, while actor 0's comes from the snapshot. */
    f->actors[2].hp = saved_roster_hp == 1 ? 2 : 1;
    f->rt->hero[0].xp ^= UINT64_C(1);
    CHECK(rename(atomic_soft_dir, atomic_soft_hold) == 0);
    FILE *obstruction = fopen(atomic_soft_dir, "wb");
    CHECK(obstruction);
    CHECK(fclose(obstruction) == 0);
    const int obstructed_save = rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS,
                                                          &f->nav, atomic_soft_path);
    CHECK(remove(atomic_soft_dir) == 0);
    CHECK(rename(atomic_soft_hold, atomic_soft_dir) == 0);
    CHECK(obstructed_save == -1);
    CHECK(rvn_app_runtime_quick_load(f->rt, &f->world, &f->walkmap, &f->catalog,
                                    f->actors, ACTORS, &f->nav, atomic_soft_path) == 0);
    CHECK(f->actors[0].hp == saved_hp && f->actors[2].hp == saved_roster_hp &&
          f->rt->hero[0].xp == saved_xp);

    const uint64_t before_digest = f->rt->runtime_digest;
    const int32_t before_x = f->nav.walker.x;
    CHECK(rvn_app_runtime_quick_load(f->rt, &f->world, &f->walkmap, &f->catalog,
                                    f->actors, ACTORS, &f->nav, f->save_path) == -1);
    CHECK(f->rt->runtime_digest == before_digest && f->nav.walker.x == before_x &&
          f->world.level == (int32_t)saved_depth && f->rt->hero[0].xp == saved_xp);

    const uint64_t saved_walk = rvn_walkmap_hash(&f->walkmap);
    f->rt->cfg.abyssal_depth = 4;
    /* Floor preparation stitches the configured depth during Endless initialization. */
    f->rt->endless_ready = 0;
    CHECK(rvn_app_runtime_prepare_abyssal_floor(f->rt, &f->world, &f->walkmap,
                                               &f->catalog, &f->nav, diag, sizeof diag) == 0);
    CHECK(f->world.level == 4 && rvn_endless_floor_digest(&f->rt->floor) != saved_floor);
    CHECK(rvn_app_runtime_quick_load(f->rt, &f->world, &f->walkmap, &f->catalog,
                                    f->actors, ACTORS, &f->nav, endless_save_path) == 0);
    CHECK(f->world.level == (int32_t)saved_depth &&
          rvn_endless_floor_digest(&f->rt->floor) == saved_floor &&
          rvn_walkmap_hash(&f->walkmap) == saved_walk);

    char save_dir[sizeof temp_root + sizeof "/saves"];
    snprintf(save_dir, sizeof save_dir, "%s/saves", temp_root);
    f->rt->cfg.save_dir = save_dir;
    CHECK(press(f, RVN_ACT_PAUSE, 1) == 1);
    CHECK(rvn_screen_current(&f->rt->screen) == RVN_SCREEN_PAUSE);
    for (unsigned i = 0; i < 4; ++i)
        CHECK(press(f, RVN_ACT_MOVE_Y, RVN_NAV_AXIS_MAX) == 1);
    CHECK(press(f, RVN_ACT_MENU_CONFIRM, 1) == 1);
    CHECK(rvn_screen_current(&f->rt->screen) == RVN_SCREEN_LOAD_SAVE &&
          f->rt->screen.save_mode == 1);
    CHECK(press(f, RVN_ACT_MENU_CONFIRM, 1) == 1);
    CHECK(f->rt->pending_save_op == RVN_APP_SAVE_OP_SAVE && f->rt->pending_save_slot == 0);
    CHECK(rvn_app_runtime_process_save_op(f->rt, &f->world, &f->walkmap,
                                          &f->catalog, f->actors, ACTORS, &f->nav) == 0);
    char slot_path[sizeof save_dir + sizeof "/slot1.rvns"];
    snprintf(slot_path, sizeof slot_path, "%s/slot1.rvns", save_dir);
    struct stat slot_stat;
    CHECK(stat(slot_path, &slot_stat) == 0 && S_ISREG(slot_stat.st_mode));
    CHECK(rvn_screen_current(&f->rt->screen) == RVN_SCREEN_PAUSE);
    CHECK(press(f, RVN_ACT_PAUSE, 1) == 1);
    CHECK(rvn_screen_current(&f->rt->screen) == RVN_SCREEN_GAMEPLAY);
    const uint64_t menu_xp = f->rt->hero[0].xp;
    const int32_t menu_x = f->nav.walker.x;

    f->rt->hero[0].xp = 1;
    ++f->nav.walker.x;
    CHECK(press(f, RVN_ACT_PAUSE, 1) == 1);
    CHECK(rvn_screen_current(&f->rt->screen) == RVN_SCREEN_PAUSE);
    for (unsigned i = 0; i < 5; ++i)
        CHECK(press(f, RVN_ACT_MOVE_Y, RVN_NAV_AXIS_MAX) == 1);
    CHECK(press(f, RVN_ACT_MENU_CONFIRM, 1) == 1);
    CHECK(rvn_screen_current(&f->rt->screen) == RVN_SCREEN_LOAD_SAVE &&
          f->rt->screen.save_mode == 0);
    CHECK(press(f, RVN_ACT_MENU_CONFIRM, 1) == 1);
    CHECK(f->rt->pending_save_op == RVN_APP_SAVE_OP_LOAD && f->rt->pending_save_slot == 0);
    CHECK(rvn_app_runtime_process_save_op(f->rt, &f->world, &f->walkmap,
                                          &f->catalog, f->actors, ACTORS, &f->nav) >= 1);
    CHECK(f->rt->hero[0].xp == menu_xp && f->nav.walker.x == menu_x &&
          rvn_screen_current(&f->rt->screen) == RVN_SCREEN_GAMEPLAY);

    char town_save_path[sizeof temp_root + sizeof "/town.sav"];
    snprintf(town_save_path, sizeof town_save_path, "%s/town.sav", temp_root);
    rvn_app_runtime_destroy(f->rt);
    cfg.abyssal_depth = 0;
    cfg.data_dir = NULL;
    f->rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
    CHECK(f->rt);
    CHECK(rvn_app_runtime_init_world(f->rt, NULL, NULL, &f->catalog, &f->chars,
                                     &town_nav, 0, diag, sizeof diag) == 0);
    CHECK(f->rt->endless_ready && f->rt->session.active_floor_depth == 0);
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &town_nav, town_save_path) == 0);
    CHECK(rvn_app_runtime_quick_load(f->rt, NULL, NULL, NULL,
                                    f->actors, ACTORS, &town_nav, town_save_path) == 0);

    rvn_app_runtime_destroy(f->rt);
    cfg.abyssal_depth = 3;
    f->rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
    CHECK(f->rt);
    CHECK(rvn_app_runtime_prepare_abyssal_floor(f->rt, &f->world, &f->walkmap,
                                               &f->catalog, &f->nav, diag, sizeof diag) == 0);
    CHECK(init_world(f, diag, sizeof diag) == 0);
    CHECK(f->rt->abyssal_installed == 1 && f->world.level == 3);
    const int32_t abyssal_level = f->world.level;
    const int32_t abyssal_x = f->nav.walker.x;
    const uint64_t abyssal_digest = f->rt->runtime_digest;
    CHECK(rvn_app_runtime_quick_load(f->rt, &f->world, &f->walkmap, &f->catalog,
                                    f->actors, ACTORS, &f->nav, town_save_path) == -1);
    CHECK(f->world.level == abyssal_level && f->nav.walker.x == abyssal_x &&
          f->rt->abyssal_installed == 1 && f->rt->runtime_digest == abyssal_digest);

    rvn_app_runtime_destroy(f->rt);
    cfg.endless_module_path = NULL;
    f->rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
    CHECK(f->rt);
    diag[0] = '\0';
    CHECK(init_world(f, diag, sizeof diag) == -1 && diag[0] != '\0');
    CHECK(f->rt->endless_ready == 0);

    rvn_app_runtime_destroy(f->rt);
    const struct rvn_app_live_cfg vanilla_cfg = {0};
    f->rt = rvn_app_runtime_create(&vanilla_cfg, WIDTH, HEIGHT);
    CHECK(f->rt && !f->rt->endless_ready);
    char sidecar[sizeof endless_save_path + sizeof ".endless"];
    struct stat status;
    snprintf(sidecar, sizeof sidecar, "%s.endless", endless_save_path);
    CHECK(lstat(endless_save_path, &status) == 0 && S_ISREG(status.st_mode));
    CHECK(lstat(sidecar, &status) == 0 && S_ISDIR(status.st_mode));
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &town_nav, endless_save_path) == 0);
    CHECK(lstat(sidecar, &status) == -1 && errno == ENOENT);
    CHECK(rvn_app_runtime_quick_load(f->rt, NULL, NULL, NULL,
                                    f->actors, ACTORS, &town_nav, endless_save_path) == 0);
    return 0;
}

static int start_hardcore_run(struct fixture *f, const struct rvn_app_live_cfg *cfg)
{
    char diag[RVN_ENDLESS_DIAG_CAP] = {0};
    rvn_app_runtime_destroy(f->rt);
    reset_actors(f);
    f->rt = rvn_app_runtime_create(cfg, WIDTH, HEIGHT);
    CHECK(f->rt);
    CHECK(rvn_app_runtime_prepare_abyssal_floor(f->rt, &f->world, &f->walkmap,
                                               &f->catalog, &f->nav, diag, sizeof diag) == 0);
    CHECK(init_world(f, diag, sizeof diag) == 0);
    CHECK(f->rt->endless_ready && f->rt->coop_active &&
          f->rt->session.active_seat_mask == (1u << cfg->coop_seats) - 1u &&
          !f->rt->hero[0].hc_dead &&
          !f->rt->hero[1].hc_dead);
    return 0;
}

static int check_hardcore_death(struct fixture *f)
{
    const struct rvn_app_live_cfg no_save_cfg = {
        .endless_on = 1, .endless_module_path = f->rvm_path,
        .endless_hardcore = 1, .save_dir = NULL
    };
    char diag[RVN_ENDLESS_DIAG_CAP] = {0};
    struct rvn_app_runtime *no_save_rt = rvn_app_runtime_create(&no_save_cfg, WIDTH, HEIGHT);
    CHECK(no_save_rt);
    const int no_save_result = rvn_app_runtime_init_world(no_save_rt, &f->world, &f->walkmap,
        &f->catalog, &f->chars, &f->nav, 0, diag, sizeof diag);
    rvn_app_runtime_destroy(no_save_rt);
    CHECK(no_save_result != 0);

    char hc_save_dir[sizeof temp_root + sizeof "/hardcore"];
    char atomic_path[sizeof hc_save_dir + sizeof "/atomic.sav"];
    char surviving_path[sizeof hc_save_dir + sizeof "/surviving.sav"];
    snprintf(hc_save_dir, sizeof hc_save_dir, "%s/hardcore", temp_root);
    snprintf(atomic_path, sizeof atomic_path, "%s/atomic.sav", hc_save_dir);
    snprintf(surviving_path, sizeof surviving_path, "%s/surviving.sav", hc_save_dir);
    CHECK(mkdir(hc_save_dir, 0700) == 0);
    const struct rvn_app_live_cfg cfg = {
        .endless_on = 1, .endless_module_path = f->rvm_path, .coop_seats = 2,
        .endless_hardcore = 1, .save_dir = hc_save_dir, .abyssal_depth = 3
    };
    CHECK(start_hardcore_run(f, &cfg) == 0);
    const uint64_t run1_session_id = f->rt->session.session_id;
    const uint64_t run1_char0_id = f->rt->hero[0].char_id;
    const uint64_t run1_char1_id = f->rt->hero[1].char_id;

    f->actors[0].hp = 640;
    rvn_endless_grant_xp(&f->rt->hero[0], 300u, NULL);
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &f->nav, atomic_path) == 0);

    f->rt->coop_combatants[1].hp = 0;
    f->rt->coop_combatants[1].state = RVN_COMBAT_DEAD;
    tick(f, 1);
    CHECK(f->rt->hero[1].hc_dead == 1 && (f->rt->session.active_seat_mask & 2u) == 0 &&
          f->rt->coop.seats[1].alive == 0 && f->rt->fallen_sample_count == 1);
    const struct rvn_cmd cast = {
        .seat = 1, .kind = RVN_DEV_PAD, .edge = RVN_EDGE_PRESS,
        .action = RVN_ACT_CAST, .value = 1
    };
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cast, f->actors, ACTORS, &f->nav, &f->rng) == 0);

    struct rvn_endless_fallen_entry *entries = NULL;
    size_t count = 0;
    const enum rvn_endless_err err = rvn_endless_fallen_load(hc_save_dir, &entries, &count);
    const int found = err == RVN_ENDLESS_OK && count == 1 && entries &&
                      entries[0].char_id == run1_char1_id && entries[0].death_tick == 1;
    free(entries);
    CHECK(found);

    CHECK(rvn_app_runtime_quick_load(f->rt, &f->world, &f->walkmap, &f->catalog,
                                    f->actors, ACTORS, &f->nav, atomic_path) == -1);
    CHECK(f->actors[0].hp > 0 && f->rt->session.active_seat_mask == 1u &&
          f->rt->hero[1].hc_dead == 1 && f->rt->coop.seats[1].alive == 0);
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &f->nav, surviving_path) == 0);
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &f->nav, surviving_path) == 0);

    CHECK(start_hardcore_run(f, &cfg) == 0);
    const uint64_t run2_session_id = f->rt->session.session_id;
    const uint64_t run2_char0_id = f->rt->hero[0].char_id;
    const uint64_t run2_char1_id = f->rt->hero[1].char_id;
    CHECK(run2_session_id != run1_session_id);
    CHECK(run2_char0_id != run1_char0_id && run2_char1_id != run1_char1_id);
    /* Keep Run 2's IDs reserved when loading Run 1 into this runtime. */
    CHECK(rvn_endless_char_save(hc_save_dir, &f->rt->hero[0]) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_char_save(hc_save_dir, &f->rt->hero[1]) == RVN_ENDLESS_OK);
    CHECK(rvn_endless_session_create(hc_save_dir, &f->rt->session) == RVN_ENDLESS_OK);
    CHECK(rvn_app_runtime_quick_load(f->rt, &f->world, &f->walkmap, &f->catalog,
                                    f->actors, ACTORS, &f->nav, surviving_path) == 0);
    CHECK(f->rt->session.session_id == run1_session_id &&
          f->rt->hero[0].char_id == run1_char0_id && f->rt->hero[1].char_id == run1_char1_id &&
          f->actors[0].hp > 0 && f->rt->session.active_seat_mask == 1u &&
          f->rt->hero[1].hc_dead == 1 && f->rt->coop.seats[1].alive == 0);

    f->actors[0].hp = 0;
    f->actors[0].state = RVN_COMBAT_DEAD;
    tick(f, 2);
    CHECK(f->rt->hero[0].hc_dead == 1 && f->rt->session.active_seat_mask == 0 &&
          rvn_screen_current(&f->rt->screen) == RVN_SCREEN_ENDLESS_FALLEN);
    f->rt->hero[0].xp = 1;
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &f->nav, atomic_path) == -1);
    CHECK(rvn_app_runtime_quick_load(f->rt, &f->world, &f->walkmap, &f->catalog,
                                    f->actors, ACTORS, &f->nav, surviving_path) == -1);
    CHECK(f->actors[0].hp == 0 && f->rt->hero[0].xp == 1 &&
          f->rt->session.active_seat_mask == 0);

    struct rvn_endless_fallen_entry *fallen = NULL;
    size_t fallen_count = 0;
    enum rvn_endless_err fallen_err = rvn_endless_fallen_load(hc_save_dir, &fallen, &fallen_count);
    free(fallen);
    CHECK(fallen_err == RVN_ENDLESS_OK && fallen_count == 2);

    char alive_a_path[sizeof hc_save_dir + sizeof "/alive_a.sav"];
    snprintf(alive_a_path, sizeof alive_a_path, "%s/alive_a.sav", hc_save_dir);
    CHECK(start_hardcore_run(f, &cfg) == 0);
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &f->nav, alive_a_path) == 0);
    const uint64_t run_a_session_id = f->rt->session.session_id;
    const uint64_t run_a_char0_id = f->rt->hero[0].char_id;
    const uint64_t run_a_char1_id = f->rt->hero[1].char_id;

    CHECK(start_hardcore_run(f, &cfg) == 0);
    CHECK(f->rt->session.session_id != run1_session_id &&
          f->rt->session.session_id != run2_session_id &&
          f->rt->session.session_id != run_a_session_id);
    CHECK(f->rt->hero[0].char_id != run1_char0_id && f->rt->hero[0].char_id != run2_char0_id &&
          f->rt->hero[1].char_id != run1_char1_id && f->rt->hero[1].char_id != run2_char1_id);
    CHECK(f->rt->hero[0].char_id != run_a_char0_id && f->rt->hero[1].char_id != run_a_char1_id);

    f->actors[0].hp = 0;
    f->actors[0].state = RVN_COMBAT_DEAD;
    tick(f, 1);
    CHECK(f->rt->hero[0].hc_dead == 1 && f->rt->session.active_seat_mask == 2u);
    fallen = NULL;
    fallen_count = 0;
    fallen_err = rvn_endless_fallen_load(hc_save_dir, &fallen, &fallen_count);
    free(fallen);
    CHECK(fallen_err == RVN_ENDLESS_OK && fallen_count >= 3);
    CHECK(rvn_app_runtime_quick_load(f->rt, &f->world, &f->walkmap, &f->catalog,
                                    f->actors, ACTORS, &f->nav, alive_a_path) == 0);
    CHECK(f->rt->session.session_id == run_a_session_id &&
          f->rt->hero[0].char_id == run_a_char0_id);

    char hc3_dir[sizeof temp_root + sizeof "/hc3"];
    char hc3_path[sizeof hc3_dir + sizeof "/surviving.sav"];
    snprintf(hc3_dir, sizeof hc3_dir, "%s/hc3", temp_root);
    snprintf(hc3_path, sizeof hc3_path, "%s/surviving.sav", hc3_dir);
    CHECK(mkdir(hc3_dir, 0700) == 0);
    struct rvn_app_live_cfg hc3_cfg = cfg;
    hc3_cfg.save_dir = hc3_dir;
    hc3_cfg.coop_seats = 3;
    hc3_cfg.endless_players_n = 3;
    CHECK(start_hardcore_run(f, &hc3_cfg) == 0);
    CHECK(f->rt->session.players_n == 3);
    f->rt->coop_combatants[2].hp = 0;
    f->rt->coop_combatants[2].state = RVN_COMBAT_DEAD;
    tick(f, 1);
    tick(f, 2);
    CHECK(f->rt->session.active_seat_mask == 3u && f->rt->session.players_n == 2);
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &f->nav, hc3_path) == 0);
    CHECK(rvn_app_runtime_quick_load(f->rt, &f->world, &f->walkmap, &f->catalog,
                                    f->actors, ACTORS, &f->nav, hc3_path) == 0);
    return 0;
}

static int check_hardcore_death_retry(struct fixture *f)
{
    char retry_path[sizeof f->retry_hc_dir + sizeof "/retry.sav"];
    char obstruction[sizeof f->retry_hc_dir + sizeof "/endless"];
    char diag[RVN_ENDLESS_DIAG_CAP] = {0};
    snprintf(f->retry_hc_dir, sizeof f->retry_hc_dir, "%s/retry_hc", temp_root);
    snprintf(retry_path, sizeof retry_path, "%s/retry.sav", f->retry_hc_dir);
    snprintf(obstruction, sizeof obstruction, "%s/endless", f->retry_hc_dir);
    CHECK(mkdir(f->retry_hc_dir, 0700) == 0);

    const struct rvn_app_live_cfg cfg = {
        .endless_on = 1, .endless_module_path = f->rvm_path, .coop_seats = 1,
        .endless_hardcore = 1, .save_dir = f->retry_hc_dir, .abyssal_depth = 3
    };
    rvn_app_runtime_destroy(f->rt);
    reset_actors(f);
    f->rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
    CHECK(f->rt);
    CHECK(rvn_app_runtime_prepare_abyssal_floor(f->rt, &f->world, &f->walkmap,
                                               &f->catalog, &f->nav, diag, sizeof diag) == 0);
    CHECK(init_world(f, diag, sizeof diag) == 0);
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &f->nav, retry_path) == 0);

    FILE *file = fopen(obstruction, "wb");
    CHECK(file);
    CHECK(fclose(file) == 0);
    f->actors[0].hp = 0;
    f->actors[0].state = RVN_COMBAT_DEAD;
    tick(f, 1);
    tick(f, 2);
    CHECK(f->rt->hero[0].hc_dead == 1);
    CHECK(rvn_app_runtime_flush_pending_deaths(f->rt) == -1);
    CHECK(f->rt->pending_hc_death_mask != 0);
    CHECK(strcmp(f->rt->toast, "HARDCORE SAVE ERROR") == 0);
    CHECK(rvn_app_runtime_quick_save(f->rt, f->actors, ACTORS, &f->nav, retry_path) == -1);
    CHECK(f->rt->pending_hc_death_mask != 0);
    CHECK(rvn_app_runtime_quick_load(f->rt, &f->world, &f->walkmap, &f->catalog,
                                    f->actors, ACTORS, &f->nav, retry_path) == -1);
    CHECK(f->rt->pending_hc_death_mask != 0);

    const struct rvn_cmd menu_move = { .action = RVN_ACT_MOVE_Y, .edge = RVN_EDGE_PRESS,
                                      .value = 1 };
    f->rt->screen.endless_enabled = 0;
    rvn_app_runtime_handle_cmd(f->rt, &menu_move, f->actors, ACTORS, &f->nav, &f->rng);
    CHECK(f->rt->endless_ready == 1 && f->rt->screen.endless_enabled == 1 &&
          f->rt->pending_hc_death_mask != 0);
    CHECK(rvn_screen_current(&f->rt->screen) == RVN_SCREEN_ERROR);
    CHECK(rvn_screen_pop(&f->rt->screen) == 0);
    f->rt->screen.endless_hardcore = 0;
    rvn_app_runtime_handle_cmd(f->rt, &menu_move, f->actors, ACTORS, &f->nav, &f->rng);
    CHECK(f->rt->endless_ready == 1 && f->rt->screen.endless_hardcore == 1 &&
          f->rt->cfg.endless_hardcore == 1 && f->rt->pending_hc_death_mask != 0);
    CHECK(rvn_screen_current(&f->rt->screen) == RVN_SCREEN_ERROR);
    CHECK(rvn_screen_pop(&f->rt->screen) == 0);

    CHECK(remove(obstruction) == 0);
    CHECK(rvn_app_runtime_flush_pending_deaths(f->rt) == 0);
    CHECK(rvn_screen_current(&f->rt->screen) == RVN_SCREEN_ENDLESS_FALLEN);
    CHECK(rvn_app_runtime_menu_blocks_gameplay(f->rt));
    tick(f, 3);
    CHECK(f->rt->pending_hc_death_mask == 0);

    struct rvn_endless_fallen_entry *fallen = NULL;
    size_t fallen_count = 0;
    const enum rvn_endless_err err = rvn_endless_fallen_load(f->retry_hc_dir, &fallen, &fallen_count);
    const int found = err == RVN_ENDLESS_OK && fallen_count == 1 && fallen &&
                      fallen[0].char_id == f->rt->hero[0].char_id;
    free(fallen);
    CHECK(found);
    CHECK(rvn_app_runtime_quick_load(f->rt, &f->world, &f->walkmap, &f->catalog,
                                    f->actors, ACTORS, &f->nav, retry_path) == -1);
    return 0;
}

static int check_coop_hardcore_enemy_attack(struct fixture *f,
                                            const struct rvn_char_catalog *chars)
{
    struct rvn_combat_rules rules;
    rvn_combat_rules_defaults(&rules);
    f->actors[0].char_idx = 0;
    f->actors[0].hp = 0;
    f->actors[0].state = RVN_COMBAT_DEAD;

    struct rvn_combatant *seat1 = &f->rt->coop_combatants[1];
    const struct rvn_walker *walker = &f->rt->coop.seats[1].nav.walker;
    seat1->char_idx = 0;
    seat1->x = walker->x;
    seat1->y = walker->y;
    seat1->z = walker->z;
    seat1->hp = seat1->max_hp = 100;
    struct rvn_combatant *enemy = &f->actors[1];
    enemy->char_idx = 1;
    enemy->is_player = 0;
    enemy->weapon_damage = 40;
    enemy->attack_mod = 100;
    enemy->x = seat1->x - 24;
    enemy->y = seat1->y;
    enemy->z = seat1->z;
    enemy->facing = rvn_nav_facing_from_delta(24, 0);

    CHECK(rvn_combat_start_attack(enemy, chars, 0, 24) == 0);
    for (uint64_t t = 1; t <= 6; ++t) {
        rvn_app_runtime_step_combat(f->rt, t, f->actors, 2, &rules, chars, NULL);
        rvn_app_runtime_tick(f->rt, t, &f->walkmap, f->actors, 2, chars, &f->nav, NULL);
    }
    CHECK(f->rt->hero[0].hc_dead == 1);
    CHECK(seat1->hp > 0 && seat1->hp < 100);
    CHECK(f->rt->hero[1].hc_dead == 0 && f->rt->coop.seats[1].alive == 1);

    seat1->hp = 1;
    enemy->x = seat1->x - 24;
    enemy->y = seat1->y;
    enemy->z = seat1->z;
    CHECK(rvn_combat_start_attack(enemy, chars, 0, 24) == 0);
    for (uint64_t t = 7; t <= 12; ++t) {
        rvn_app_runtime_step_combat(f->rt, t, f->actors, 2, &rules, chars, NULL);
        rvn_app_runtime_tick(f->rt, t, &f->walkmap, f->actors, 2, chars, &f->nav, NULL);
    }
    CHECK(seat1->hp == 0 && seat1->state == RVN_COMBAT_DEAD);
    CHECK(f->rt->hero[1].hc_dead == 1 && f->rt->coop.seats[1].alive == 0);
    return 0;
}

static int check_coop_endless_melee_proc(struct fixture *f,
                                        const struct rvn_char_catalog *chars)
{
    struct rvn_combat_rules rules;
    rvn_combat_rules_defaults(&rules);
    struct rvn_combatant *seat1 = &f->rt->coop_combatants[1];
    struct rvn_combatant *enemy = &f->actors[1];
    f->rt->char_catalog = chars;
    f->actors[0].char_idx = 0;
    *enemy = (struct rvn_combatant){
        .char_idx = 1, .is_player = 0, .level = 1, .hp = 200, .max_hp = 200,
        .x = seat1->x - 24, .y = seat1->y, .z = seat1->z
    };
    seat1->weapon_damage = 10;
    f->rt->seat_gear_mods[1].affix_totals[RVN_AFFIX_FLAT_DAMAGE] = 15;
    /* Zero damage modifiers and armor give 10 melee damage plus 15 proc damage. */
    const int32_t hit_damage = 25;
    const struct rvn_cmd attack = {
        .kind = RVN_DEV_PAD, .seat = 1, .edge = RVN_EDGE_PRESS, .action = RVN_ACT_ATTACK
    };
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &attack, f->actors, 2, &f->nav, NULL) == 1);
    CHECK(seat1->state == RVN_COMBAT_WINDUP);
    /* Omit the leader nav so patrol movement cannot change the melee geometry. */
    for (uint64_t t = 1; t <= 6; ++t) {
        rvn_app_runtime_step_combat(f->rt, t, f->actors, 2, &rules, chars, NULL);
        rvn_app_runtime_tick(f->rt, t, &f->walkmap, f->actors, 2, chars, NULL, NULL);
    }
    CHECK(f->rt->total_procs == 1 && f->rt->hero[1].xp > 0);
    CHECK(enemy->hp == 200 - hit_damage);

    const int32_t hp = enemy->hp;
    const uint64_t xp = f->rt->hero[1].xp;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &attack, f->actors, 2, &f->nav, NULL) == 1);
    CHECK(seat1->state == RVN_COMBAT_WINDUP);
    for (uint64_t t = 20; t <= 25; ++t)
        rvn_app_runtime_tick(f->rt, t, &f->walkmap, f->actors, 2, chars, NULL, NULL);
    CHECK(f->rt->total_procs == 2 && f->rt->hero[1].xp > xp);
    CHECK(enemy->hp == hp - hit_damage);
    return 0;
}

static int check_endless_coop_combat(struct fixture *f)
{
    struct rvn_char_def defs[] = {
        { .groups = "player", .enemies = "monster", .attack_count = 1 },
        { .groups = "monster", .enemies = "player", .attack_count = 1 }
    };
    struct rvn_char_attack attacks[] = {
        { .weapon_mask = RVN_WM_HAND, .impact_tick = 3, .next_wait_ticks = 6 }
    };
    const struct rvn_char_catalog chars = {
        .chars = defs, .char_count = sizeof defs / sizeof defs[0],
        .attacks = attacks, .attack_count = sizeof attacks / sizeof attacks[0]
    };
    char save_dir[sizeof temp_root + sizeof "/coop_hc"];
    snprintf(save_dir, sizeof save_dir, "%s/coop_hc", temp_root);
    CHECK(mkdir(save_dir, 0700) == 0);
    const struct rvn_app_live_cfg hc_cfg = {
        .coop_seats = 2, .endless_on = 1, .endless_module_path = f->rvm_path,
        .endless_hardcore = 1, .save_dir = save_dir, .abyssal_depth = 3
    };
    const struct rvn_app_live_cfg cfg = {
        .coop_seats = 2, .endless_on = 1, .endless_module_path = f->rvm_path,
        .abyssal_depth = 3
    };
    int status = start_hardcore_run(f, &hc_cfg) || check_coop_hardcore_enemy_attack(f, &chars);
    if (status == 0)
        status = start_hardcore_run(f, &cfg) || check_coop_endless_melee_proc(f, &chars);

    rvn_app_runtime_destroy(f->rt);
    f->rt = NULL;
    reset_actors(f);
    return status ? -1 : 0;
}

static int check_local_versus(struct fixture *f)
{
    static struct rvn_char_def defs[] = {
        { .groups = "player", .enemies = "monster", .attack_count = 1 }
    };
    static struct rvn_char_attack attacks[] = {
        { .weapon_mask = RVN_WM_HAND, .impact_tick = 3, .next_wait_ticks = 6 }
    };
    static const struct rvn_char_catalog chars = {
        .chars = defs, .char_count = 1, .attacks = attacks, .attack_count = 1
    };
    struct rvn_screen_mgr screen;
    struct rvn_screen_item items[RVN_SCREEN_MAX_ITEMS];
    struct rvn_cmd cmd = {
        .kind = RVN_DEV_PAD, .edge = RVN_EDGE_PRESS, .action = RVN_ACT_MENU_CONFIRM
    };
    rvn_screen_init(&screen, WIDTH, HEIGHT);
    CHECK(rvn_screen_push(&screen, RVN_SCREEN_MP_LOBBY) == 0);
    CHECK(rvn_screen_items(&screen, items, RVN_SCREEN_MAX_ITEMS) >= 3);
    CHECK(strcmp(items[0].label, "Start Co-op") == 0 &&
          strcmp(items[2].label, "Ruleset: Co-op") == 0);
    screen.focus[screen.depth - 1] = 2;
    CHECK(rvn_screen_handle_cmd(&screen, &cmd) == 1);
    CHECK(rvn_screen_items(&screen, items, RVN_SCREEN_MAX_ITEMS) >= 3);
    CHECK(screen.mp_ruleset_idx == 1 && strcmp(items[0].label, "Start Versus") == 0 &&
          strcmp(items[2].label, "Ruleset: Versus") == 0);
    CHECK(rvn_screen_handle_cmd(&screen, &cmd) == 1);
    CHECK(rvn_screen_items(&screen, items, RVN_SCREEN_MAX_ITEMS) >= 3);
    CHECK(screen.mp_ruleset_idx == 2 && strcmp(items[0].label, "Start Duel") == 0 &&
          strcmp(items[2].label, "Ruleset: Duel/PK") == 0);

    const struct rvn_app_live_cfg cfg = { .versus_on = 1, .coop_seats = 3 };
    f->rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
    CHECK(f->rt && rvn_app_runtime_init_world(f->rt, NULL, &f->walkmap, NULL, &chars,
                                              &f->nav, 0, NULL, 0) == 0);
    CHECK(f->rt->coop_active == 1 && f->rt->mp_active == 1 &&
          f->rt->versus_pking == RVN_MP_PK_ALL);
    snprintf(f->actors[0].name, sizeof f->actors[0].name, "%s", "Campaign Hero");
    f->actors[0].hp = 73; f->actors[0].max_hp = 120;
    rvn_app_runtime_apply_combat_roster(f->rt, f->actors, 1);
    f->nav = f->rt->coop.seats[0].nav;
    f->actors[0].hp = 10; f->actors[0].max_hp = 100; f->actors[0].char_idx = 0;
    struct rvn_combatant *attacker = &f->rt->coop_combatants[1];
    attacker->x = f->actors[0].x + 24; attacker->y = f->actors[0].y; attacker->z = f->actors[0].z;
    f->rt->coop.seats[1].nav.walker.x = attacker->x;
    f->rt->coop.seats[1].nav.walker.y = attacker->y;
    f->rt->coop.seats[1].nav.walker.z = attacker->z;
    f->rt->coop_combatants[2].x = attacker->x + 250;
    f->rt->coop.seats[2].nav.walker.x = f->rt->coop_combatants[2].x;
    cmd.seat = 1; cmd.action = RVN_ACT_ATTACK;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    struct rvn_combatant *out_of_arc = &f->rt->coop_combatants[2];
    out_of_arc->x = attacker->x + 12; out_of_arc->y = attacker->y;
    f->rt->coop.seats[2].nav.walker.x = out_of_arc->x;
    f->rt->coop.seats[2].nav.walker.y = out_of_arc->y;
    const int32_t out_of_arc_hp = out_of_arc->hp;
    struct rvn_combat_rules rules;
    rvn_combat_rules_defaults(&rules);
    for (uint64_t t = 1; t <= 6; ++t) {
        rvn_app_runtime_step_combat(f->rt, t, f->actors, 1, &rules, &chars, NULL);
        rvn_app_runtime_tick(f->rt, t, &f->walkmap, f->actors, 1, &chars, &f->nav, NULL);
    }
    CHECK(f->actors[0].hp == 0 && f->rt->seat_kills[1] == 1 && f->rt->seat_deaths[0] == 1);
    CHECK(out_of_arc->hp == out_of_arc_hp);
    CHECK(f->rt->mp.chars[0].corpse_present == 1 && f->rt->mp.chars[0].corpse_gold > 0);
    const uint32_t gold = f->rt->mp.chars[1].gold;
    const uint32_t corpse_gold = f->rt->mp.chars[0].corpse_gold;
    cmd.action = RVN_ACT_INTERACT; cmd.seat = 1;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    CHECK(f->rt->mp.chars[1].gold == gold + corpse_gold);
    for (uint64_t t = 7; t < 99; ++t)
        rvn_app_runtime_tick(f->rt, t, &f->walkmap, f->actors, 1, &chars, &f->nav, NULL);
    CHECK(f->rt->coop.seats[0].alive == 1 && f->actors[0].hp > 0 && f->rt->coop.split == 0);
    CHECK(rvn_screen_push(&f->rt->screen, RVN_SCREEN_MP_LOBBY) == 0);
    f->rt->screen.mp_ruleset_idx = 0;
    f->rt->screen.focus[f->rt->screen.depth - 1u] = 0;
    cmd.action = RVN_ACT_MENU_CONFIRM; cmd.seat = 0; cmd.edge = RVN_EDGE_PRESS;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    rvn_app_runtime_tick(f->rt, 100, &f->walkmap, f->actors, 1, &chars, &f->nav, NULL);
    CHECK(strcmp(f->actors[0].name, "Campaign Hero") == 0 &&
          f->actors[0].hp == 73 && f->actors[0].max_hp == 120);
    const uint64_t blank = clear_frame(f);
    rvn_app_runtime_draw_ui(f->rt, &f->frame, &f->font, WIDTH, HEIGHT);
    CHECK(rvn_frame_hash(&f->frame) != blank);
    rvn_app_runtime_destroy(f->rt); f->rt = NULL;
    reset_actors(f);

    const struct rvn_app_live_cfg selectable = { .versus_on = 2, .coop_seats = 2 };
    f->rt = rvn_app_runtime_create(&selectable, WIDTH, HEIGHT);
    CHECK(f->rt && rvn_app_runtime_init_world(f->rt, NULL, &f->walkmap, NULL, &chars,
                                              &f->nav, 0, NULL, 0) == 0);
    rvn_app_runtime_apply_combat_roster(f->rt, f->actors, 1);
    CHECK(strcmp(f->actors[0].name, f->rt->mp.chars[0].name) == 0 &&
          f->actors[0].max_hp == f->rt->coop.seats[0].max_hp);
    attacker = &f->rt->coop_combatants[1];
    attacker->x = f->actors[0].x + 24; attacker->y = f->actors[0].y; attacker->z = f->actors[0].z;
    f->rt->coop.seats[1].nav.walker.x = attacker->x;
    f->rt->coop.seats[1].nav.walker.y = attacker->y;
    f->rt->coop.seats[1].nav.walker.z = attacker->z;
    f->rt->coop.seats[1].nav.facing = RVN_FACE_W;
    attacker->facing = RVN_FACE_W;
    f->actors[0].char_idx = 0;
    const int32_t hp = f->actors[0].hp;
    attacker->state = RVN_COMBAT_WINDUP; attacker->state_tick = 2;
    attacker->state_duration = 6; attacker->active_attack = 0; attacker->hit_resolved = 0;
    rvn_app_runtime_step_combat(f->rt, 1, f->actors, 1, &rules, &chars, NULL);
    CHECK(f->actors[0].hp == hp);
    CHECK(rvn_screen_push(&f->rt->screen, RVN_SCREEN_MP_LOBBY) == 0);
    f->rt->screen.focus[f->rt->screen.depth - 1u] = 3;
    cmd.action = RVN_ACT_MENU_CONFIRM; cmd.edge = RVN_EDGE_PRESS; cmd.seat = 0;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    cmd.seat = 1;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    f->rt->screen.focus[f->rt->screen.depth - 1u] = 0;
    cmd.action = RVN_ACT_MENU_CONFIRM;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    CHECK(f->rt->mp.chars[0].pk_opt_in == 1 && f->rt->mp.chars[1].pk_opt_in == 1);
    attacker->state = RVN_COMBAT_WINDUP; attacker->state_tick = 2;
    attacker->state_duration = 6; attacker->active_attack = 0; attacker->hit_resolved = 0;
    rvn_app_runtime_step_combat(f->rt, 2, f->actors, 1, &rules, &chars, NULL);
    CHECK(f->actors[0].hp < hp);
    f->actors[0].hp = 1; f->actors[0].poison_ticks = 1;
    attacker->state = RVN_COMBAT_IDLE;
    rvn_app_runtime_step_combat(f->rt, 3, f->actors, 1, &rules, &chars, NULL);
    CHECK(f->actors[0].hp == 0 && f->rt->seat_kills[1] == 0 &&
          f->rt->mp.chars[0].corpse_present == 0);
    for (uint64_t t = 4; t < 8; ++t)
        rvn_app_runtime_tick(f->rt, t, &f->walkmap, f->actors, 1, &chars, &f->nav, NULL);
    CHECK(f->actors[0].hp == 0);
    f->actors[0].hp = hp; f->actors[0].state = RVN_COMBAT_IDLE;
    f->rt->coop.seats[0].alive = 1;
    CHECK(rvn_screen_push(&f->rt->screen, RVN_SCREEN_MP_LOBBY) == 0);
    f->rt->screen.focus[f->rt->screen.depth - 1u] = 3;
    cmd.action = RVN_ACT_MENU_CONFIRM; cmd.edge = RVN_EDGE_PRESS; cmd.seat = 0;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    cmd.seat = 1;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    f->rt->screen.focus[f->rt->screen.depth - 1u] = 0;
    cmd.action = RVN_ACT_MENU_CONFIRM;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    cmd.action = RVN_ACT_CAST;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    CHECK(f->actors[0].hp == hp);
    CHECK(rvn_screen_push(&f->rt->screen, RVN_SCREEN_MP_LOBBY) == 0);
    f->rt->screen.focus[f->rt->screen.depth - 1u] = 3;
    cmd.action = RVN_ACT_MENU_CONFIRM; cmd.edge = RVN_EDGE_PRESS; cmd.seat = 0;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    cmd.seat = 1;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    f->rt->screen.focus[f->rt->screen.depth - 1u] = 0;
    cmd.action = RVN_ACT_MENU_CONFIRM;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    cmd.action = RVN_ACT_CAST;
    f->rt->seat_spell_cooldown[1] = 0;
    CHECK(rvn_app_runtime_handle_cmd(f->rt, &cmd, f->actors, 1, &f->nav, NULL) == 1);
    CHECK(f->actors[0].hp < hp);
    rvn_app_runtime_destroy(f->rt); f->rt = NULL;
    reset_actors(f);

    const char *owner = getenv("RVN_OWNER_DIR");
    if (owner && *owner) {
        char path[4096];
        const int n = snprintf(path, sizeof path, "%s/Modules/Deathmatch1.rvm", owner);
        CHECK(n > 0 && (size_t)n < sizeof path);
        const struct rvn_app_live_cfg retail = { .versus_on = 1, .coop_seats = 2, .mp_module_path = path };
        f->rt = rvn_app_runtime_create(&retail, WIDTH, HEIGHT);
        CHECK(f->rt && rvn_app_runtime_init_world(f->rt, NULL, &f->walkmap, NULL, &chars,
                                                  &f->nav, 0, NULL, 0) == 0);
        CHECK(f->rt->mp_active == 1 && strcmp(f->rt->mp.mod.display_name, "Stairway of Death") == 0);
        CHECK(f->rt->mp.chars[0].chr_source_hash != 0 && f->rt->mp.chars[1].chr_source_hash != 0);
        rvn_app_runtime_destroy(f->rt); f->rt = NULL;
    }
    return 0;
}

static int check_retail_sav(void)
{
    const struct rvn_app_live_cfg cfg = {0};
    struct rvn_app_runtime *rt = rvn_app_runtime_create(&cfg, WIDTH, HEIGHT);
    struct rvn_campaign campaign;
    char path[sizeof temp_root + sizeof "/retail.sav"];
    char missing[sizeof temp_root + sizeof "/missing/retail.sav"];
    int32_t value = 0;
    CHECK(rt != NULL);
    rvn_campaign_init(&campaign, "Test", 1);
    rt->campaign = &campaign;
    snprintf(path, sizeof path, "%s/retail.sav", temp_root);
    snprintf(missing, sizeof missing, "%s/missing/retail.sav", temp_root);
    CHECK(rvn_script_vm_set_var(&campaign.vm, "rvn_test_sav_var", 42) == RVN_SCRIPT_OK);
    CHECK(rvn_app_runtime_export_retail_sav(rt, path) == 0);
    CHECK(rvn_script_vm_set_var(&campaign.vm, "rvn_test_sav_var", 999) == RVN_SCRIPT_OK);
    CHECK(rvn_app_runtime_import_retail_sav(rt, missing) == -1);
    CHECK(rvn_app_runtime_export_retail_sav(rt, missing) == -1);
    CHECK(rvn_script_vm_get_var(&campaign.vm, "rvn_test_sav_var", &value) && value == 999);
    CHECK(rvn_app_runtime_import_retail_sav(rt, path) == 0);
    CHECK(rvn_script_vm_get_var(&campaign.vm, "rvn_test_sav_var", &value) && value == 42);
    {
        struct rvn_combatant actor = {0};
        struct rvn_nav_actor nav = {0};
        char chr_path[sizeof temp_root + sizeof "/retail.chr"];
        snprintf(chr_path, sizeof chr_path, "%s/retail.chr", temp_root);
        nav.level = 4; nav.walker.x = 120; nav.walker.y = 240; nav.walker.z = 16;
        actor.hp = 77; actor.mana = 22; actor.stamina = 33;
        campaign.sheet.level = 4; campaign.sheet.stats[0] = 24;
        CHECK(rvn_app_runtime_export_retail_sav_live(rt, &actor, 1, &nav, path) == 0);
        nav.level = 9;
        CHECK(rvn_app_runtime_export_retail_chr_live(rt, &actor, 1, &nav, chr_path) == 0);
        memset(&actor, 0, sizeof actor); memset(&nav, 0, sizeof nav);
        campaign.sheet.level = 1; campaign.sheet.stats[0] = 1;
        CHECK(rvn_script_vm_set_var(&campaign.vm, "rvn_test_sav_var", 999) == RVN_SCRIPT_OK);
        CHECK(rvn_app_runtime_import_retail_sav_live(rt, NULL, NULL, NULL, &actor, 1, &nav, path) == 0);
        CHECK(nav.level == 4 && nav.walker.x == 120 && nav.walker.y == 240 && nav.walker.z == 16);
        CHECK(actor.hp == 77 && actor.mana == 22 && actor.stamina == 33);
        CHECK(campaign.sheet.level == 4 && campaign.sheet.stats[0] == 24);
        CHECK(rvn_script_vm_get_var(&campaign.vm, "rvn_test_sav_var", &value) && value == 42);
        {
            struct rvn_walkmap walk;
            const uint8_t cell = 1;
            rvn_walkmap_init(&walk);
            CHECK(rvn_script_vm_set_var(&campaign.vm, "rvn_test_sav_var", 999) == RVN_SCRIPT_OK);
            CHECK(rvn_app_runtime_import_retail_sav_live(rt, NULL, &walk, NULL,
                                                         &actor, 1, &nav, path) == -1);
            CHECK(rvn_script_vm_get_var(&campaign.vm, "rvn_test_sav_var", &value) && value == 999);
            CHECK(rvn_walkmap_stamp_grid(&walk, 160, 240, -1, 0, 0, 0,
                                         &cell, 1, 1) == RVN_WALK_OK);
            CHECK(rvn_app_runtime_import_retail_sav_live(rt, NULL, &walk, NULL,
                                                         &actor, 1, &nav, path) == 0);
            int16_t height = rvn_walkmap_sample(&walk, nav.walker.x, nav.walker.y);
            CHECK(height != RVN_WALK_VOID && height != RVN_WALK_BLOCKED);
            CHECK(campaign.hero.x == nav.walker.x && campaign.hero.y == nav.walker.y &&
                  campaign.hero.z == nav.walker.z);
            rt->live_walkmap = NULL;
            rvn_walkmap_free(&walk);
        }
        memset(&actor, 0, sizeof actor); campaign.sheet.level = 1; campaign.sheet.stats[0] = 1;
        CHECK(rvn_app_runtime_import_retail_chr_live(rt, &actor, 1, &nav, chr_path) == 0);
        CHECK(actor.hp == 77 && actor.mana == 22 && actor.stamina == 33);
        CHECK(campaign.sheet.level == 4 && campaign.sheet.stats[0] == 24);
        CHECK(campaign.level_id == 4 && campaign.hero.x == nav.walker.x &&
              campaign.hero.y == nav.walker.y && campaign.hero.z == nav.walker.z);
        CHECK(unlink(chr_path) == 0);
    }
    CHECK(unlink(path) == 0);
    rt->campaign = NULL;
    rvn_campaign_free(&campaign);
    rvn_app_runtime_destroy(rt);
    return 0;
}

static int run_gate(void)
{
    CHECK(check_cast_input() == 0);
    CHECK(mkdir(RVN_TEST_TMP_DIR, 0700) == 0 || errno == EEXIST);
    struct fixture *f = calloc(1, sizeof *f);
    CHECK(f);
    int status = -1;
    if (mkdtemp(temp_root)) {
        status = check_retail_sav() || check_pack(f) || init_fixture(f) || check_cast_hostility(f) ||
                 check_coop_formation_goals(f) || check_coop_attack(f) || check_vanilla(f) ||
                 check_menu_endless_toggle(f) || check_intro_movie(f) || check_endless(f) ||
                 check_hardcore_death(f) || check_hardcore_death_retry(f) ||
                 check_endless_coop_combat(f) || check_local_versus(f);
        rvn_app_runtime_destroy(f->rt);
        if (nftw(temp_root, remove_entry, 16, FTW_DEPTH | FTW_PHYS) != 0) {
            perror("nftw runtime temp root");
            status = -1;
        }
        (void)rmdir(RVN_TEST_TMP_DIR);
    } else {
        perror("mkdtemp runtime temp root");
    }

    rvn_ui_font_free(&f->font);
    rvn_frame_free(&f->frame);
    rvn_char_catalog_free(&f->chars);
    rvn_catalog_free(&f->catalog);
    rvn_world_free(&f->world);
    rvn_walkmap_free(&f->walkmap);
    if (status == 0) {
        const uint64_t man_digest = f->man_digest;
        const uint64_t van_digest = f->van_digest;
        const uint64_t end_digest = f->end_digest;
        printf("RUNTIME_LIVE_DIGEST rvm=%016" PRIx64 " vanilla=%016" PRIx64 " endless=%016" PRIx64 "\n",
               man_digest, van_digest, end_digest);
    }
    free(f);
    return status;
}

int main(void)
{
    return run_gate() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
