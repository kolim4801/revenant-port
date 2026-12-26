#include "ui/screen.h"
#include "ui/ui.h"
#include "render/render.h"
#include "input/input.h"
#include "core/core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); exit(EXIT_FAILURE); } } while (0)
static struct rvn_cmd pad_cmd(enum rvn_action a, enum rvn_cmd_edge e, int16_t v)
{
    return (struct rvn_cmd){ .action = a, .edge = e, .value = v };
}

static void pad_text_key(struct rvn_screen_mgr *m, uint32_t key)
{
    const uint32_t cols = 10;
    struct rvn_cmd cmd;

    CHECK(rvn_screen_current(m) == RVN_SCREEN_TEXT_ENTRY);
    while (m->text_cursor / cols != key / cols) {
        cmd = pad_cmd(RVN_ACT_MOVE_Y, RVN_EDGE_HOLD,
                      m->text_cursor / cols < key / cols ? 24000 : -24000);
        CHECK(rvn_screen_handle_cmd(m, &cmd) == 1);
        cmd = pad_cmd(RVN_ACT_MOVE_Y, RVN_EDGE_RELEASE, 0);
        rvn_screen_handle_cmd(m, &cmd);
    }
    while (m->text_cursor % cols != key % cols) {
        cmd = pad_cmd(RVN_ACT_MOVE_X, RVN_EDGE_HOLD,
                      m->text_cursor % cols < key % cols ? 24000 : -24000);
        CHECK(rvn_screen_handle_cmd(m, &cmd) == 1);
        cmd = pad_cmd(RVN_ACT_MOVE_X, RVN_EDGE_RELEASE, 0);
        rvn_screen_handle_cmd(m, &cmd);
    }
    cmd = pad_cmd(RVN_ACT_MENU_CONFIRM, RVN_EDGE_PRESS, 0);
    CHECK(rvn_screen_handle_cmd(m, &cmd) == 1);
}

static uint64_t run_pad_sequence(void)
{
    struct rvn_screen_mgr m;
    struct rvn_frame fb = {0};
    struct rvn_ui_font font = {0};
    const char *const choices[] = { "First", "Second" };
#define SEND(a, e, v) do { struct rvn_cmd cmd = pad_cmd(RVN_ACT_##a, RVN_EDGE_##e, v); rvn_screen_handle_cmd(&m, &cmd); } while (0)
#define TAP(a) SEND(a, PRESS, 0)
#define AT(s) CHECK(rvn_screen_current(&m) == RVN_SCREEN_##s)
#define FOCUS m.focus[m.depth - 1]
#define STEP(v) do { SEND(MOVE_Y, HOLD, v); SEND(MOVE_Y, RELEASE, 0); } while (0)
#define GO(i) do { uint32_t target = (i); while (FOCUS != target) { uint32_t old = FOCUS; STEP(FOCUS < target ? 24000 : -24000); CHECK(FOCUS != old); } TAP(MENU_CONFIRM); } while (0)

    rvn_screen_init(&m, 640, 480);
    AT(STARTUP); TAP(MENU_CONFIRM); AT(MAIN_MENU);
    GO(2u); AT(MP_LOBBY); GO(1u); AT(TEXT_ENTRY);
    CHECK(rvn_screen_is_gameplay_ctx(&m) == 0);
    CHECK(strcmp(m.text_buf, "Hero") == 0);
    for (size_t i = 0; i < sizeof "Hero" - 1; ++i)
        pad_text_key(&m, 38); /* DEL */
    CHECK(m.text_len == 0);
    const uint32_t name_keys[] = {15, 27, 36, 14, 10, 39}; /* P1_OK, then OK */
    for (size_t i = 0; i < sizeof name_keys / sizeof name_keys[0]; ++i)
        pad_text_key(&m, name_keys[i]);
    AT(MP_LOBBY); CHECK(strcmp(m.mp_player_name, "P1_OK") == 0);
    GO(1u); AT(TEXT_ENTRY); pad_text_key(&m, 38);
    CHECK(strcmp(m.text_buf, "P1_O") == 0);
    TAP(MENU_BACK); AT(MP_LOBBY); CHECK(strcmp(m.mp_player_name, "P1_OK") == 0);
    GO(2u); CHECK(m.mp_ruleset_idx == 1);
    GO(3u); AT(MAIN_MENU);

    GO(3u); AT(EDITOR); GO(1u); AT(TEXT_ENTRY);
    CHECK(rvn_frame_alloc(&fb, 640, 480) == 0 && rvn_ui_font_init_builtin(&font) == 0);
    CHECK(rvn_screen_draw(&m, &fb, &font) == 0 && rvn_frame_hash(&fb) != 0);
    CHECK(strcmp(m.text_buf, "CustomMod") == 0);
    for (size_t i = 0; i < sizeof "CustomMod" - 1; ++i)
        CHECK(rvn_screen_text_input(&m, '\b') == 1);
    CHECK(m.text_len == 0);
    for (const char *ch = "Mod_9"; *ch; ++ch)
        CHECK(rvn_screen_text_input(&m, *ch) == 1);
    CHECK(rvn_screen_text_input(&m, '\n') == 1);
    AT(EDITOR); CHECK(strcmp(m.editor_save_name, "Mod_9") == 0);
    GO(2u); CHECK(m.editor_playtest_requested == 1);
    GO(3u); AT(MAIN_MENU);

    GO(0u); AT(NEW_GAME); TAP(MENU_BACK); GO(1u); AT(LOAD_SAVE); TAP(MENU_BACK);
    GO(2u); AT(MP_LOBBY); TAP(MENU_BACK); GO(3u); AT(EDITOR);
    GO(0u); CHECK(rvn_screen_is_gameplay_ctx(&m) == 1); TAP(PAUSE);
    CHECK(rvn_screen_is_gameplay_ctx(&m) == 0); TAP(MENU_BACK);
    GO(4u); AT(OPTIONS); GO(0u); CHECK(m.opts.master_vol == 100);
    GO(1u); CHECK(m.opts.music_vol == 90); GO(1u); CHECK(m.opts.music_vol == 100); GO(1u); CHECK(m.opts.music_vol == 0);
    GO(2u); CHECK(m.opts.backend_sw == 1); TAP(MENU_BACK);
    GO(5u); AT(CREDITS); TAP(MENU_BACK); GO(6u); AT(CONFIRM); TAP(MENU_BACK); AT(MAIN_MENU);
    uint32_t before = FOCUS;
    SEND(MOVE_Y, HOLD, 24000); SEND(MOVE_Y, HOLD, 24000); CHECK(FOCUS == (before + 1) % 7);
    SEND(MOVE_Y, RELEASE, 0); SEND(MOVE_Y, HOLD, 24000); CHECK(FOCUS == (before + 2) % 7);
    SEND(MOVE_Y, RELEASE, 0); GO(0u); AT(NEW_GAME); TAP(MENU_CONFIRM); AT(LOADING);
    TAP(MENU_CONFIRM); AT(GAMEPLAY);
    rvn_screen_set_dialogue(&m, choices, 2); CHECK(rvn_screen_push(&m, RVN_SCREEN_DIALOGUE) == 0);
    AT(DIALOGUE); GO(1u); CHECK(m.selected_slot == 1); AT(GAMEPLAY);
    CHECK(rvn_screen_push(&m, RVN_SCREEN_SHOP) == 0); AT(SHOP); GO(0u); AT(SHOP); GO(2u); AT(GAMEPLAY);
    TAP(PAUSE); AT(PAUSE);
    GO(1u); AT(INVENTORY); GO(0u); AT(INVENTORY); TAP(MENU_BACK); AT(PAUSE);
    GO(2u); AT(SPELLS); TAP(MENU_BACK); AT(PAUSE);
    GO(3u); AT(MAP); TAP(MENU_BACK); AT(PAUSE);
    GO(4u); AT(LOAD_SAVE); CHECK(m.save_mode == 1); GO(0u); AT(PAUSE);
    GO(5u); AT(LOAD_SAVE); CHECK(m.save_mode == 0); TAP(MENU_BACK); AT(PAUSE);
    GO(6u); AT(OPTIONS); TAP(MENU_BACK); AT(PAUSE);
    rvn_screen_show_error(&m, "Test error"); AT(ERROR); TAP(MENU_CONFIRM); AT(PAUSE);
    CHECK(rvn_screen_draw(&m, &fb, &font) == 0 && rvn_frame_hash(&fb) != 0);
    struct rvn_screen_item items[16]; uint32_t count = rvn_screen_items(&m, items, 16), quit = 0;
    while (quit < count && strncmp(items[quit].label, "Quit", 4) != 0) ++quit;
    CHECK(quit < count); GO(quit); AT(CONFIRM); GO(0u); AT(QUIT); CHECK(m.should_quit == 1);
    rvn_ui_font_free(&font); rvn_frame_free(&fb); return rvn_screen_digest(&m);
}

static void test_options_extended(void)
{
    struct rvn_screen_mgr m;
    struct rvn_screen_item items[8];
    struct rvn_cmd confirm = pad_cmd(RVN_ACT_MENU_CONFIRM, RVN_EDGE_PRESS, 0);
    struct rvn_cmd move = pad_cmd(RVN_ACT_MOVE_X, RVN_EDGE_PRESS, 24000);
    rvn_screen_init(&m, 640, 480);
    CHECK(rvn_screen_push(&m, RVN_SCREEN_OPTIONS) == 0);
    CHECK(rvn_screen_items(&m, items, 8) == 8);
    for (uint32_t i = 0; i < 4; ++i) {
        m.focus[m.depth - 1] = i;
        CHECK(rvn_screen_handle_cmd(&m, &confirm) == 1);
    }
    CHECK(m.opts.master_vol == 100 && m.opts.music_vol == 90);
    CHECK(m.opts.backend_sw == 1 && m.opts.show_fps == 1);
    m.focus[m.depth - 1] = 4;
    CHECK(m.opts.gamma_x100 == 100 && rvn_screen_handle_cmd(&m, &confirm) == 1);
    CHECK(m.opts.gamma_x100 == 120);
    CHECK(rvn_screen_handle_cmd(&m, &move) == 1 && m.opts.gamma_x100 == 130);
    move.value = -24000;
    CHECK(rvn_screen_handle_cmd(&m, &move) == 1 && m.opts.gamma_x100 == 120);
    m.opts.gamma_x100 = 60;
    CHECK(rvn_screen_handle_cmd(&m, &move) == 1 && m.opts.gamma_x100 == 60);
    m.opts.gamma_x100 = 180; move.value = 24000;
    CHECK(rvn_screen_handle_cmd(&m, &move) == 1 && m.opts.gamma_x100 == 180);
    m.focus[m.depth - 1] = 5;
    CHECK(m.opts.violence_level == 2 && rvn_screen_handle_cmd(&m, &confirm) == 1);
    CHECK(m.opts.violence_level == 3 && rvn_screen_handle_cmd(&m, &confirm) == 1);
    CHECK(m.opts.violence_level == 0);
    move.value = -24000;
    CHECK(rvn_screen_handle_cmd(&m, &move) == 1 && m.opts.violence_level == 0);
    move.value = 24000;
    CHECK(rvn_screen_handle_cmd(&m, &move) == 1 && m.opts.violence_level == 1);
    m.opts.violence_level = 3;
    CHECK(rvn_screen_handle_cmd(&m, &move) == 1 && m.opts.violence_level == 3);
    m.focus[m.depth - 1] = 6;
    CHECK(m.opts.enhanced_gfx == 1 && rvn_screen_handle_cmd(&m, &confirm) == 1);
    CHECK(m.opts.enhanced_gfx == 0 && rvn_screen_handle_cmd(&m, &confirm) == 1);
    CHECK(m.opts.enhanced_gfx == 1 && rvn_screen_handle_cmd(&m, &move) == 1);
    CHECK(m.opts.enhanced_gfx == 0);
    uint64_t digest = rvn_screen_digest(&m);
    CHECK(digest == rvn_screen_digest(&m));
    ++m.opts.gamma_x100; CHECK(digest != rvn_screen_digest(&m)); --m.opts.gamma_x100;
    --m.opts.violence_level; CHECK(digest != rvn_screen_digest(&m)); ++m.opts.violence_level;
    m.opts.enhanced_gfx ^= 1u; CHECK(digest != rvn_screen_digest(&m));
    m.opts.enhanced_gfx ^= 1u; CHECK(digest == rvn_screen_digest(&m));
}

static void test_controller_reachability_and_render(void)
{ uint64_t first = run_pad_sequence(), second = run_pad_sequence(); CHECK(first != 0 && first == second); }

#undef SEND
#undef TAP
#undef AT
#undef FOCUS
#undef STEP
#undef GO
static struct rvn_in_event touch_press_at(int x, int y)
{
    return (struct rvn_in_event){
        .kind = RVN_DEV_TOUCH, .id = 1, .code = 1, .value = 1,
        .x = x * 32768 / 640, .y = y * 32768 / 480
    };
}

static struct rvn_in_event touch_press_item(const struct rvn_screen_mgr *m, uint32_t idx)
{
    struct rvn_screen_item items[16];
    CHECK(idx < rvn_screen_items(m, items, 16) && idx < 16);
    return touch_press_at(items[idx].rect.x + items[idx].rect.w / 2,
                          items[idx].rect.y + items[idx].rect.h / 2);
}

static void touch_tap(struct rvn_screen_mgr *m, struct rvn_in_event ev, uint64_t *tick)
{
    struct rvn_cmd cmd;
    rvn_input_event(&ev); ev.value = 0; rvn_input_event(&ev);
    rvn_input_begin_tick((*tick)++);
    CHECK(rvn_input_take(0, &cmd) == 1 && cmd.action == RVN_ACT_MENU_CONFIRM && cmd.edge == RVN_EDGE_PRESS);
    CHECK(rvn_input_take(0, &cmd) == 1 && cmd.edge == RVN_EDGE_RELEASE);
    CHECK(rvn_input_take(0, &cmd) == 0);
    CHECK(rvn_screen_handle_pointer(m, ev.x, ev.y, RVN_DEV_TOUCH, 1) == 1);
}

static void touch_tap_item(struct rvn_screen_mgr *m, uint32_t idx, uint64_t *tick)
{
    touch_tap(m, touch_press_item(m, idx), tick);
}

static void touch_hold_into_gameplay(struct rvn_screen_mgr *m, uint64_t *tick)
{
    struct rvn_cmd cmd;
    CHECK(rvn_input_context() == RVN_CTX_MENU);
    struct rvn_in_event press = touch_press_item(m, 0);
    rvn_input_event(&press);
    rvn_input_begin_tick((*tick)++);
    CHECK(rvn_input_take(0, &cmd) == 1 && cmd.action == RVN_ACT_MENU_CONFIRM &&
          cmd.edge == RVN_EDGE_PRESS);
    CHECK(rvn_input_take(0, &cmd) == 0);
    CHECK(rvn_screen_handle_pointer(m, press.x, press.y, RVN_DEV_TOUCH, 1) == 1);
    CHECK(rvn_input_context() == RVN_CTX_GAMEPLAY);

    const struct rvn_in_event events[] = {
        {.kind = RVN_DEV_TOUCH, .id = 1, .code = 1, .value = 1,
         .x = 20000, .y = 20000, .flags = RVN_IEV_MOTION},
        {.kind = RVN_DEV_MOUSE, .id = 1, .code = 1, .value = 1, .flags = RVN_IEV_TOUCHMOUSE},
        {.kind = RVN_DEV_MOUSE, .id = 1, .code = 1, .value = 0, .flags = RVN_IEV_TOUCHMOUSE},
        {.kind = RVN_DEV_TOUCH, .id = 1, .code = 1, .value = 0, .x = 20000, .y = 20000},
    };
    for (size_t i = 0; i < sizeof events / sizeof events[0]; ++i) {
        rvn_input_event(&events[i]);
        rvn_input_begin_tick((*tick)++);
        CHECK(rvn_input_take(0, &cmd) == 0);
    }
}

static void test_touch_suppression_regression(void)
{
    struct rvn_screen_mgr m; struct rvn_cmd cmd; uint64_t tick = 0;
    struct rvn_screen_item items[16]; uint32_t next = 0;
    rvn_input_init();
    rvn_input_device_attach(1, RVN_DEV_KB); rvn_input_device_attach(1, RVN_DEV_MOUSE);
    rvn_input_device_attach(10, RVN_DEV_PAD); rvn_input_device_attach(1, RVN_DEV_TOUCH);
    rvn_screen_init(&m, 640, 480); CHECK(rvn_input_context() == RVN_CTX_MENU);
    uint32_t count = rvn_screen_items(&m, items, 16);
    while (next < count && strncmp(items[next].label, "Continue", 8) != 0) ++next;
    touch_tap_item(&m, next, &tick);
    for (unsigned i = 0; i < 3; ++i) touch_tap_item(&m, 0, &tick);
    CHECK(rvn_screen_current(&m) == RVN_SCREEN_GAMEPLAY && rvn_input_context() == RVN_CTX_GAMEPLAY);
    for (unsigned editor = 0; editor < 2; ++editor) {
        uint32_t prev_dropped = rvn_input_dropped();
        struct rvn_in_event ev = {.kind = RVN_DEV_TOUCH, .id = 1, .code = 1, .value = 1, .x = 16384, .y = 16384};
        rvn_input_event(&ev); ev.value = 0; rvn_input_event(&ev);
        ev.flags = RVN_IEV_TOUCHMOUSE; ev.value = 1; rvn_input_event(&ev); ev.value = 0; rvn_input_event(&ev);
        rvn_input_begin_tick(tick++); CHECK(rvn_input_dropped() > prev_dropped && rvn_input_take(0, &cmd) == 0);
        if (!editor) {
            CHECK(rvn_screen_handle_pointer(&m, 16384, 16384, RVN_DEV_TOUCH, 1) == 0);
            ev = (struct rvn_in_event){.kind = RVN_DEV_MOUSE, .id = 1, .code = 1, .value = 1, .x = 320, .y = 240};
            rvn_input_event(&ev); ev.value = 0; rvn_input_event(&ev); rvn_input_begin_tick(tick++);
            CHECK(rvn_input_take(0, &cmd) == 1 && cmd.action == RVN_ACT_ATTACK);
            while (rvn_input_take(0, &cmd)) {}
        }
        ev = (struct rvn_in_event){.kind = RVN_DEV_KB, .id = 1, .code = 'p', .value = 1};
        rvn_input_event(&ev); ev.value = 0; rvn_input_event(&ev); rvn_input_begin_tick(tick++);
        CHECK(rvn_input_take(0, &cmd) == 1 && cmd.action == RVN_ACT_PAUSE && cmd.edge == RVN_EDGE_PRESS);
        rvn_screen_handle_cmd(&m, &cmd);
        CHECK(rvn_input_take(0, &cmd) == 1 && cmd.edge == RVN_EDGE_RELEASE);
        CHECK(rvn_screen_current(&m) == (editor ? RVN_SCREEN_EDITOR : RVN_SCREEN_PAUSE) && rvn_input_context() == RVN_CTX_MENU);
        touch_tap_item(&m, 0, &tick); CHECK(rvn_input_context() == RVN_CTX_GAMEPLAY);
        if (!editor) { CHECK(rvn_screen_current(&m) == RVN_SCREEN_GAMEPLAY); CHECK(rvn_screen_replace(&m, RVN_SCREEN_EDITOR) == 0); touch_tap_item(&m, 0, &tick); CHECK(rvn_input_context() == RVN_CTX_GAMEPLAY); }
    }

    CHECK(rvn_screen_replace(&m, RVN_SCREEN_GAMEPLAY) == 0);
    CHECK(rvn_screen_push(&m, RVN_SCREEN_PAUSE) == 0);
    touch_hold_into_gameplay(&m, &tick);
    CHECK(rvn_screen_current(&m) == RVN_SCREEN_GAMEPLAY);
    CHECK(rvn_screen_replace(&m, RVN_SCREEN_EDITOR) == 0);
    touch_hold_into_gameplay(&m, &tick);
    CHECK(rvn_screen_current(&m) == RVN_SCREEN_EDITOR && m.editor_viewport_active == 1);

    CHECK(rvn_screen_push(&m, RVN_SCREEN_MP_LOBBY) == 0);
    touch_tap_item(&m, 1, &tick);
    CHECK(rvn_screen_current(&m) == RVN_SCREEN_TEXT_ENTRY && rvn_input_context() == RVN_CTX_MENU);
    /* At 640x480 the keyboard starts at (80, 212), with 48x38 cells. */
    const int row_center = 212 + 3 * 38 + (38 - 3) / 2;
    touch_tap(&m, touch_press_at(80 + 6 * 48 + (48 - 3) / 2, row_center), &tick);
    CHECK(rvn_screen_current(&m) == RVN_SCREEN_TEXT_ENTRY && m.text_cursor == 36);
    touch_tap(&m, touch_press_at(80 + 9 * 48 + (48 - 3) / 2, row_center), &tick);
    CHECK(rvn_screen_current(&m) == RVN_SCREEN_MP_LOBBY);
    CHECK(strcmp(m.mp_player_name, "Hero_") == 0);
    rvn_input_shutdown();
}
static void test_error_dismissal(void)
{
    struct rvn_screen_mgr m;
    struct rvn_cmd confirm = pad_cmd(RVN_ACT_MENU_CONFIRM, RVN_EDGE_PRESS, 0);
    struct rvn_cmd back = pad_cmd(RVN_ACT_MENU_BACK, RVN_EDGE_PRESS, 0);

    rvn_screen_init(&m, 640, 480);
    CHECK(rvn_screen_replace(&m, RVN_SCREEN_ERROR) == 0);
    CHECK(rvn_screen_handle_cmd(&m, &confirm) == 1 && rvn_screen_current(&m) == RVN_SCREEN_MAIN_MENU);

    CHECK(rvn_screen_replace(&m, RVN_SCREEN_ERROR) == 0);
    CHECK(rvn_screen_handle_cmd(&m, &back) == 1 && rvn_screen_current(&m) == RVN_SCREEN_MAIN_MENU);

    rvn_screen_init(&m, 640, 480);
    for (uint32_t i = 1; i < RVN_SCREEN_STACK_MAX; ++i)
        CHECK(rvn_screen_push(&m, RVN_SCREEN_OPTIONS) == 0);
    rvn_screen_show_error(&m, "Full");
    CHECK(m.depth == RVN_SCREEN_STACK_MAX && rvn_screen_current(&m) == RVN_SCREEN_ERROR);
    CHECK(rvn_screen_handle_cmd(&m, &confirm) == 1);
    CHECK(rvn_screen_current(&m) == RVN_SCREEN_OPTIONS && m.depth == RVN_SCREEN_STACK_MAX - 1);
    rvn_screen_init(&m, 320, 240);
    CHECK(rvn_screen_replace(&m, RVN_SCREEN_PAUSE) == 0);
    struct rvn_screen_item items[RVN_SCREEN_MAX_ITEMS];
    uint32_t n = rvn_screen_items(&m, items, RVN_SCREEN_MAX_ITEMS);
    CHECK(n == 9);
    for (uint32_t i = 0; i < n; ++i) {
        CHECK(items[i].rect.x >= 0 && items[i].rect.y >= 0);
        CHECK(items[i].rect.w > 0 && items[i].rect.h > 0);
        CHECK(items[i].rect.x + items[i].rect.w <= 320);
        CHECK(items[i].rect.y + items[i].rect.h <= 240);
    }
    CHECK(rvn_screen_handle_pointer(&m, items[n - 1].rect.x + items[n - 1].rect.w / 2,
          items[n - 1].rect.y + items[n - 1].rect.h / 2, RVN_DEV_MOUSE, 1) == 1);
    CHECK(rvn_screen_current(&m) == RVN_SCREEN_CONFIRM);
}

static void test_endless_screens(void)
{
    static const char *const main_labels[] = {
        "New Game", "Load Game", "Multiplayer", "Map Editor", "Options", "Credits", "Quit",
    };
    static const struct {
        enum rvn_screen_id id;
        const char *name;
        uint32_t count;
    } subscreens[] = {
        { RVN_SCREEN_ENDLESS_ALTAR, "Misthaven Altar", 6 },
        { RVN_SCREEN_ENDLESS_STASH, "Shared Stash", 4 },
        { RVN_SCREEN_ENDLESS_MASTERY, "Mastery Trees", 7 },
        { RVN_SCREEN_ENDLESS_CHALLENGE, "Ranked Challenge", 5 },
        { RVN_SCREEN_ENDLESS_FALLEN, "Hall of Fallen", 3 },
    };
    struct rvn_screen_mgr m;
    struct rvn_screen_item items[RVN_SCREEN_MAX_ITEMS];
    struct rvn_cmd confirm = pad_cmd(RVN_ACT_MENU_CONFIRM, RVN_EDGE_PRESS, 0);
    struct rvn_cmd cancel = pad_cmd(RVN_ACT_MENU_BACK, RVN_EDGE_PRESS, 0);
    struct rvn_cmd menu = pad_cmd(RVN_ACT_PAUSE, RVN_EDGE_PRESS, 0);
    struct rvn_cmd down = pad_cmd(RVN_ACT_MOVE_Y, RVN_EDGE_PRESS, 24000);
    struct rvn_cmd up = pad_cmd(RVN_ACT_MOVE_Y, RVN_EDGE_PRESS, -24000);
    struct rvn_cmd cmd;
    uint64_t tick = 0;

    rvn_input_init();
    CHECK(rvn_input_device_attach(1, RVN_DEV_TOUCH) == 0);
    rvn_screen_init(&m, 640, 480);
    CHECK(rvn_screen_handle_cmd(&m, &confirm) == 1);
    CHECK(rvn_screen_items(&m, items, RVN_SCREEN_MAX_ITEMS) == 7);
    for (uint32_t i = 0; i < 7; ++i) CHECK(strcmp(items[i].label, main_labels[i]) == 0);
    uint64_t vanilla_digest = rvn_screen_digest(&m);
    m.endless_enabled = 1;
    CHECK(rvn_screen_digest(&m) == vanilla_digest);
    m.endless_enabled = 0;
    CHECK(rvn_screen_handle_cmd(&m, &down) == 1 && m.focus[0] == 1);
    CHECK(rvn_screen_push(&m, RVN_SCREEN_ENDLESS_SETUP) == 0);
    CHECK(strcmp(rvn_screen_name(rvn_screen_current(&m)), "Endless Setup") == 0);
    CHECK(rvn_screen_is_gameplay_ctx(&m) == 0 && rvn_input_context() == RVN_CTX_MENU);
    CHECK(rvn_screen_items(&m, items, RVN_SCREEN_MAX_ITEMS) == 10);
    CHECK(strcmp(items[0].label, "Endless: Off") == 0);
    CHECK(strcmp(items[1].label, "Mode: Softcore") == 0);
    CHECK(strcmp(items[2].label, "Tier: Normal") == 0);
    CHECK(strcmp(items[3].label, "/players 1") == 0);

    struct rvn_in_event touch = touch_press_item(&m, 0);
    struct rvn_in_event drag = touch_press_item(&m, 4);
    drag.flags = RVN_IEV_MOTION;
    rvn_input_event(&touch);
    rvn_input_begin_tick(tick++);
    CHECK(rvn_input_take(0, &cmd) == 1 && cmd.action == RVN_ACT_MENU_CONFIRM &&
          cmd.edge == RVN_EDGE_PRESS);
    CHECK(rvn_screen_handle_pointer(&m, touch.x, touch.y, RVN_DEV_TOUCH, 1) == 1);
    CHECK(m.endless_enabled == 1);
    rvn_input_event(&drag);
    drag.flags = 0;
    rvn_input_event(&drag); /* Repeat while still held. */
    rvn_input_begin_tick(tick++);
    CHECK(rvn_input_take(0, &cmd) == 0);
    CHECK(rvn_screen_current(&m) == RVN_SCREEN_ENDLESS_SETUP && m.focus[1] == 0);
    drag.value = 0;
    rvn_input_event(&drag);
    rvn_input_begin_tick(tick++);
    CHECK(rvn_input_take(0, &cmd) == 1 && cmd.edge == RVN_EDGE_RELEASE);
    CHECK(rvn_input_take(0, &cmd) == 0);

    CHECK(rvn_screen_handle_cmd(&m, &down) == 1);
    CHECK(rvn_screen_handle_cmd(&m, &confirm) == 1 && m.endless_hardcore == 1);
    CHECK(rvn_screen_handle_cmd(&m, &down) == 1);
    for (unsigned i = 1; i <= 3; ++i) {
        CHECK(rvn_screen_handle_cmd(&m, &confirm) == 1 && m.endless_tier == i % 3u);
    }
    CHECK(rvn_screen_handle_cmd(&m, &down) == 1);
    for (unsigned i = 1; i <= 8; ++i) {
        CHECK(rvn_screen_handle_cmd(&m, &confirm) == 1 && m.endless_players_idx == i % 8u);
    }

    for (uint32_t i = 0; i < sizeof subscreens / sizeof subscreens[0]; ++i) {
        uint32_t entry = i + 4u;
        uint32_t last = subscreens[i].count - 1u;
        CHECK(rvn_screen_handle_cmd(&m, &down) == 1 && m.focus[1] == entry);
        CHECK(rvn_screen_handle_cmd(&m, &confirm) == 1);
        CHECK(rvn_screen_current(&m) == subscreens[i].id && m.focus[2] == 0);
        CHECK(strcmp(rvn_screen_name(subscreens[i].id), subscreens[i].name) == 0);
        CHECK(rvn_screen_is_gameplay_ctx(&m) == 0 && rvn_input_context() == RVN_CTX_MENU);
        CHECK(rvn_screen_items(&m, items, RVN_SCREEN_MAX_ITEMS) == subscreens[i].count);
        CHECK(strcmp(items[last].label, "Back") == 0);
        if (subscreens[i].id == RVN_SCREEN_ENDLESS_STASH) {
            CHECK(strcmp(items[0].label, "Mode: SC Stash") == 0);
            CHECK(rvn_screen_handle_cmd(&m, &confirm) == 1);
            rvn_screen_items(&m, items, 1);
            CHECK(strcmp(items[0].label, "Mode: HC Stash") == 0);
        } else if (subscreens[i].id == RVN_SCREEN_ENDLESS_CHALLENGE) {
            static const char *const objectives[] = {
                "Campaign Clear", "Uber Clear", "Abyssal Race", "Abyssal Timed",
            };
            for (unsigned j = 0; j < 4; ++j) {
                rvn_screen_items(&m, items, 1);
                CHECK(strcmp(items[0].label, objectives[j]) == 0);
                CHECK(rvn_screen_handle_cmd(&m, &confirm) == 1);
            }
            CHECK(m.endless_challenge_obj == 0);
        }
        CHECK(rvn_screen_handle_cmd(&m, &up) == 1 && m.focus[2] == last);
        CHECK(rvn_screen_handle_cmd(&m, &cancel) == 1);
        CHECK(rvn_screen_current(&m) == RVN_SCREEN_ENDLESS_SETUP && m.focus[1] == entry);
        touch_tap_item(&m, entry, &tick);
        CHECK(rvn_screen_current(&m) == subscreens[i].id && m.focus[2] == 0);
        const struct rvn_screen_rect back_rect = items[last].rect;
        CHECK(rvn_screen_handle_pointer(&m, back_rect.x + back_rect.w / 2,
              back_rect.y + back_rect.h / 2, RVN_DEV_MOUSE, 0) == 1);
        CHECK(rvn_screen_current(&m) == subscreens[i].id && m.focus[2] == last);
        touch_tap_item(&m, last, &tick);
        CHECK(rvn_screen_current(&m) == RVN_SCREEN_ENDLESS_SETUP && m.focus[1] == entry);
    }
    CHECK(rvn_screen_handle_cmd(&m, &menu) == 1);
    CHECK(rvn_screen_current(&m) == RVN_SCREEN_MAIN_MENU && m.focus[0] == 1);
    CHECK(rvn_screen_replace(&m, RVN_SCREEN_GAMEPLAY) == 0);
    CHECK(rvn_screen_handle_pointer(&m, touch.x, touch.y, RVN_DEV_TOUCH, 1) == 0);
    rvn_input_shutdown();
}

int main(void)
{
    test_controller_reachability_and_render();
    test_options_extended();
    test_touch_suppression_regression();
    test_error_dismissal();
    test_endless_screens();
    return 0;
}
