/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_UI_SCREEN_H
#define RVN_UI_SCREEN_H

#include <stddef.h>
#include <stdint.h>
#include "core/core.h"
#include "input/input.h"

struct rvn_frame;
struct rvn_ui_font;

#define RVN_SCREEN_STACK_MAX 8u
#define RVN_SCREEN_MAX_ITEMS 16u
#define RVN_SCREEN_LABEL_CAP 48u
#define RVN_SCREEN_TEXT_CAP 32u
#define RVN_SCREEN_KB_KEYS 40u

enum rvn_screen_id {
    RVN_SCREEN_STARTUP = 0, RVN_SCREEN_MAIN_MENU, RVN_SCREEN_NEW_GAME,
    RVN_SCREEN_LOAD_SAVE, RVN_SCREEN_OPTIONS, RVN_SCREEN_CREDITS,
    RVN_SCREEN_LOADING, RVN_SCREEN_GAMEPLAY, RVN_SCREEN_PAUSE,
    RVN_SCREEN_INVENTORY, RVN_SCREEN_SPELLS, RVN_SCREEN_MAP,
    RVN_SCREEN_DIALOGUE, RVN_SCREEN_SHOP, RVN_SCREEN_MP_LOBBY,
    RVN_SCREEN_EDITOR, RVN_SCREEN_CONFIRM, RVN_SCREEN_ERROR,
    RVN_SCREEN_QUIT, RVN_SCREEN_TEXT_ENTRY,
    RVN_SCREEN_ENDLESS_SETUP, RVN_SCREEN_ENDLESS_ALTAR, RVN_SCREEN_ENDLESS_STASH,
    RVN_SCREEN_ENDLESS_MASTERY, RVN_SCREEN_ENDLESS_CHALLENGE, RVN_SCREEN_ENDLESS_FALLEN,
    RVN_SCREEN_COUNT
};

struct rvn_screen_rect { int32_t x, y, w, h; };
struct rvn_screen_item {
    char label[RVN_SCREEN_LABEL_CAP];
    struct rvn_screen_rect rect;
    uint32_t tag;
    int enabled;
};
struct rvn_screen_options {
    uint8_t master_vol, music_vol, backend_sw, show_fps;
    uint8_t gamma_x100, violence_level;
    uint8_t enhanced_gfx;
};

/* Owns the screen stack, per-screen focus, and UI state. */
struct rvn_screen_mgr {
    enum rvn_screen_id stack[RVN_SCREEN_STACK_MAX];
    uint32_t focus[RVN_SCREEN_STACK_MAX];
    uint32_t depth;
    int32_t viewport_w, viewport_h;
    int save_mode, editor_viewport_active, should_quit;
    int8_t stick_latch;
    int8_t stick_latch_x;
    uint8_t text_target, mp_ruleset_idx, editor_playtest_requested;
    uint8_t mp_duel_opt_in_mask;
    uint8_t mp_start_requested;
    uint8_t mp_player_name_edited;
    uint32_t text_len, text_cursor;
    char text_prompt[RVN_SCREEN_LABEL_CAP];
    char text_buf[RVN_SCREEN_TEXT_CAP];
    char mp_player_name[RVN_SCREEN_TEXT_CAP];
    char editor_save_name[RVN_SCREEN_TEXT_CAP];
    uint32_t selected_slot, dialogue_choice_count;
    char dialogue_labels[8][RVN_SCREEN_LABEL_CAP];
    char error_msg[96];
    struct rvn_screen_options opts;
    uint64_t transitions;
    uint8_t endless_enabled, endless_hardcore, endless_tier;
    uint8_t endless_players_idx; /* Zero-based selector for /players 1 through 8. */
    uint8_t endless_stash_hc, endless_challenge_obj;
};

void rvn_screen_init(struct rvn_screen_mgr *m, int32_t vw, int32_t vh);
enum rvn_screen_id rvn_screen_current(const struct rvn_screen_mgr *m);
const char *rvn_screen_name(enum rvn_screen_id id);
int rvn_screen_is_gameplay_ctx(const struct rvn_screen_mgr *m);
void rvn_screen_sync_input_ctx(const struct rvn_screen_mgr *m);
int rvn_screen_push(struct rvn_screen_mgr *m, enum rvn_screen_id id);
int rvn_screen_replace(struct rvn_screen_mgr *m, enum rvn_screen_id id);
int rvn_screen_pop(struct rvn_screen_mgr *m);
void rvn_screen_set_dialogue(struct rvn_screen_mgr *m,
                             const char *const *labels, uint32_t count);
void rvn_screen_show_error(struct rvn_screen_mgr *m, const char *msg);
uint32_t rvn_screen_items(const struct rvn_screen_mgr *m,
                          struct rvn_screen_item *out, uint32_t cap);
int rvn_screen_handle_cmd(struct rvn_screen_mgr *m, const struct rvn_cmd *cmd);
int rvn_screen_text_input(struct rvn_screen_mgr *m, char ch);
int rvn_screen_handle_pointer(struct rvn_screen_mgr *m, int32_t x, int32_t y,
                              enum rvn_dev_kind kind, int pressed);
int rvn_screen_draw(const struct rvn_screen_mgr *m, struct rvn_frame *fb,
                    const struct rvn_ui_font *font);
void rvn_screen_hash(const struct rvn_screen_mgr *m, struct rvn_hash *h);
uint64_t rvn_screen_digest(const struct rvn_screen_mgr *m);
#endif
