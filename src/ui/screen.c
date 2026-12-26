/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ui/screen.h"
#include "ui/ui.h"
#include "render/render.h"
#include "sim/mp.h"
#include <stdio.h>
#include <string.h>

static void copy_str(char *dst, size_t cap, const char *s)
{ if (cap) snprintf(dst, cap, "%s", s ? s : ""); }
const char *rvn_screen_name(enum rvn_screen_id id)
{
    static const char *const names[RVN_SCREEN_COUNT] = {
        "startup", "main_menu", "new_game", "load_save", "options", "credits",
        "loading", "gameplay", "pause", "inventory", "spells", "map",
        "dialogue", "shop", "mp_lobby", "editor", "confirm", "error", "quit", "text_entry",
        "Endless Setup", "Misthaven Altar", "Shared Stash", "Mastery Trees",
        "Ranked Challenge", "Hall of Fallen"
    };
    return (unsigned)id < RVN_SCREEN_COUNT ? names[id] : "unknown";
}
enum rvn_screen_id rvn_screen_current(const struct rvn_screen_mgr *m)
{ return m && m->depth && m->depth <= RVN_SCREEN_STACK_MAX ? m->stack[m->depth - 1] : RVN_SCREEN_STARTUP; }
int rvn_screen_is_gameplay_ctx(const struct rvn_screen_mgr *m)
{
    if (!m) return 0;
    enum rvn_screen_id id = rvn_screen_current(m);
    return id == RVN_SCREEN_GAMEPLAY || (id == RVN_SCREEN_EDITOR && m->editor_viewport_active);
}
void rvn_screen_sync_input_ctx(const struct rvn_screen_mgr *m)
{ rvn_input_set_context(rvn_screen_is_gameplay_ctx(m) ? RVN_CTX_GAMEPLAY : RVN_CTX_MENU); }
void rvn_screen_init(struct rvn_screen_mgr *m, int32_t vw, int32_t vh)
{
    if (!m) return;
    *m = (struct rvn_screen_mgr){ .viewport_w = vw > 0 ? vw : 640, .viewport_h = vh > 0 ? vh : 480,
        .opts = { .master_vol = 80, .music_vol = 70, .gamma_x100 = 100u,
                  .violence_level = 2u, .enhanced_gfx = 1u },
        .stack = { RVN_SCREEN_STARTUP }, .depth = 1,
        .mp_player_name = "Hero", .editor_save_name = "CustomMod" };
    rvn_screen_sync_input_ctx(m);
}
int rvn_screen_push(struct rvn_screen_mgr *m, enum rvn_screen_id id)
{
    if (!m || m->depth >= RVN_SCREEN_STACK_MAX || (unsigned)id >= RVN_SCREEN_COUNT) return -1;
    m->stack[m->depth] = id; m->focus[m->depth++] = 0;
    m->stick_latch = m->stick_latch_x = 0; ++m->transitions; rvn_screen_sync_input_ctx(m); return 0;
}
int rvn_screen_replace(struct rvn_screen_mgr *m, enum rvn_screen_id id)
{
    if (!m || (unsigned)id >= RVN_SCREEN_COUNT) return -1;
    m->depth = 1; m->stack[0] = id; m->focus[0] = 0; m->editor_viewport_active = 0;
    m->stick_latch = m->stick_latch_x = 0; ++m->transitions; rvn_screen_sync_input_ctx(m); return 0;
}
int rvn_screen_pop(struct rvn_screen_mgr *m)
{
    if (!m || m->depth <= 1 || m->depth > RVN_SCREEN_STACK_MAX) return -1;
    --m->depth; m->editor_viewport_active = 0;
    m->stick_latch = m->stick_latch_x = 0; ++m->transitions; rvn_screen_sync_input_ctx(m); return 0;
}
void rvn_screen_set_dialogue(struct rvn_screen_mgr *m, const char *const *labels, uint32_t count)
{
    if (!m) return;
    m->dialogue_choice_count = labels ? (count < 8 ? count : 8) : 0;
    for (uint32_t i = 0; i < 8; ++i)
        copy_str(m->dialogue_labels[i], RVN_SCREEN_LABEL_CAP,
                 i < m->dialogue_choice_count ? labels[i] : NULL);
    m->stick_latch = m->stick_latch_x = 0;
    if (m->depth > 0 && m->depth <= RVN_SCREEN_STACK_MAX &&
        rvn_screen_current(m) == RVN_SCREEN_DIALOGUE) {
        uint32_t lim = m->dialogue_choice_count ? m->dialogue_choice_count : 1u;
        if (m->focus[m->depth - 1u] >= lim) m->focus[m->depth - 1u] = 0;
    }
    rvn_screen_sync_input_ctx(m);
}
void rvn_screen_show_error(struct rvn_screen_mgr *m, const char *msg)
{
    if (!m) return;
    copy_str(m->error_msg, sizeof m->error_msg, msg ? msg : "Error");
    if (rvn_screen_push(m, RVN_SCREEN_ERROR) == 0) return;
    if (m->depth == RVN_SCREEN_STACK_MAX) {
        m->stack[m->depth - 1u] = RVN_SCREEN_ERROR;
        m->focus[m->depth - 1u] = 0;
        m->editor_viewport_active = 0;
        m->stick_latch = m->stick_latch_x = 0;
        ++m->transitions;
        rvn_screen_sync_input_ctx(m);
        return;
    }
    rvn_screen_replace(m, RVN_SCREEN_ERROR);
}

static const char *endless_item_label(const struct rvn_screen_mgr *m,
                                      enum rvn_screen_id id, uint32_t item,
                                      const char *label)
{
    static const char *const tiers[] = { "Tier: Normal", "Tier: Nightmare", "Tier: Hell" };
    static const char *const players[] = {
        "/players 1", "/players 2", "/players 3", "/players 4",
        "/players 5", "/players 6", "/players 7", "/players 8",
    };
    static const char *const objectives[] = {
        "Campaign Clear", "Uber Clear", "Abyssal Race", "Abyssal Timed",
    };
    if (id == RVN_SCREEN_ENDLESS_SETUP) {
        switch (item) {
        case 0: return m->endless_enabled ? "Endless: On" : "Endless: Off";
        case 1: return m->endless_hardcore ? "Mode: Hardcore" : "Mode: Softcore";
        case 2: return tiers[m->endless_tier % 3u];
        case 3: return players[m->endless_players_idx % 8u];
        default: break;
        }
    }
    if (id == RVN_SCREEN_ENDLESS_STASH && item == 0)
        return m->endless_stash_hc ? "Mode: HC Stash" : "Mode: SC Stash";
    if (id == RVN_SCREEN_ENDLESS_CHALLENGE && item == 0)
        return objectives[m->endless_challenge_obj % 4u];
    return label;
}

static void format_option_label(char *out, size_t cap, const struct rvn_screen_options *opts,
                                uint32_t item, const char *label)
{
    static const char *const violence[] = { "Off", "Low", "Med", "High" };
    switch (item) {
    case 0: snprintf(out, cap, "Master Vol: %u%%", (unsigned)opts->master_vol); break;
    case 1: snprintf(out, cap, "Music Vol: %u%%", (unsigned)opts->music_vol); break;
    case 2: snprintf(out, cap, "SW Renderer: %s", opts->backend_sw ? "On" : "Off"); break;
    case 3: snprintf(out, cap, "Show FPS: %s", opts->show_fps ? "On" : "Off"); break;
    case 4: snprintf(out, cap, "Gamma: %u%%", (unsigned)opts->gamma_x100); break;
    case 5: snprintf(out, cap, "Violence: %s",
                     violence[opts->violence_level < 4u ? opts->violence_level : 0u]); break;
    case 6: snprintf(out, cap, "Enhanced GFX: %s", opts->enhanced_gfx ? "On" : "Classic"); break;
    default: copy_str(out, cap, label); break;
    }
}

uint32_t rvn_screen_items(const struct rvn_screen_mgr *m, struct rvn_screen_item *out, uint32_t cap)
{
    static const char *const labels[RVN_SCREEN_COUNT][10] = {
        [RVN_SCREEN_STARTUP] = { "Continue" },
        [RVN_SCREEN_MAIN_MENU] = { "New Game", "Load Game", "Multiplayer", "Map Editor", "Options", "Credits", "Quit" },
        [RVN_SCREEN_NEW_GAME] = { "Start", "Back" },
        [RVN_SCREEN_LOAD_SAVE] = { "Slot 1", "Slot 2", "Slot 3", "Slot 4", "Back" },
        [RVN_SCREEN_OPTIONS] = { "Master Vol", "Music Vol", "SW Renderer", "Show FPS",
            "Gamma", "Violence", "Enhanced GFX", "Back" },
        [RVN_SCREEN_CREDITS] = { "Back" },
        [RVN_SCREEN_LOADING] = { "Continue" },
        [RVN_SCREEN_PAUSE] = { "Resume", "Inventory", "Spells", "Map", "Save Game", "Load Game", "Options", "Main Menu", "Quit" },
        [RVN_SCREEN_INVENTORY] = { "Equip", "Use", "Drop", "Back" },
        [RVN_SCREEN_SPELLS] = { "Cast", "Bind", "Back" },
        [RVN_SCREEN_MAP] = { "Back" },
        [RVN_SCREEN_DIALOGUE] = { "Close" },
        [RVN_SCREEN_SHOP] = { "Buy", "Sell", "Back" },
        [RVN_SCREEN_MP_LOBBY] = { "Start Co-op", "Edit Name", "Ruleset", "Back" },
        [RVN_SCREEN_EDITOR] = { "Viewport", "Save As", "Play-Test", "Back" },
        [RVN_SCREEN_CONFIRM] = { "Yes", "No" },
        [RVN_SCREEN_ERROR] = { "OK" },
        [RVN_SCREEN_TEXT_ENTRY] = { "Cancel" },
        [RVN_SCREEN_ENDLESS_SETUP] = { "Endless: Off", "Mode: Softcore", "Tier: Normal",
            "/players 1", "Open Altar", "Open Stash", "Mastery Trees", "Ranked Challenges",
            "Hall of Fallen", "Back" },
        [RVN_SCREEN_ENDLESS_ALTAR] = { "Upgrade 3 Talismans", "Reroll Rare Affixes",
            "Punch Socket", "Targeted Craft", "3-Key Uber Portal", "Back" },
        [RVN_SCREEN_ENDLESS_STASH] = { "Mode: SC Stash", "Deposit Selected",
            "Withdraw Selected", "Back" },
        [RVN_SCREEN_ENDLESS_MASTERY] = { "Duelist Path", "Bruiser Path", "Spellsword Path",
            "Chain-Caster Path", "Summoner Path", "Spend Respec Token", "Back" },
        [RVN_SCREEN_ENDLESS_CHALLENGE] = { "Campaign Clear", "Entry: Fresh SSF",
            "Leaderboard Bucket", "Resume / Abandon", "Back" },
        [RVN_SCREEN_ENDLESS_FALLEN] = { "Fallen Ledger", "Corpse Loot Rule", "Back" },
    };
    if (!m || !m->depth || m->depth > RVN_SCREEN_STACK_MAX) return 0;
    enum rvn_screen_id id = rvn_screen_current(m);
    if ((unsigned)id >= RVN_SCREEN_COUNT) return 0;

    uint32_t n = 0;
    while (n < 10 && labels[id][n]) ++n;
    uint32_t dc = m->dialogue_choice_count <= 8u ? m->dialogue_choice_count : 8u;
    if (id == RVN_SCREEN_DIALOGUE && dc) n = dc;
    if (id == RVN_SCREEN_MP_LOBBY && m->mp_ruleset_idx == 2u) n = 5;
    if (!out || !cap) return n;

    int32_t vw = m->viewport_w > 0 ? m->viewport_w : 640;
    int32_t vh = m->viewport_h > 0 ? m->viewport_h : 480;
    int32_t w = vw > 16 ? (vw - 16 < 220 ? vw - 16 : 220) : vw;
    int32_t top = vh >= 64 ? 24 : 4, bot = vh >= 64 ? 8 : 0;
    int32_t avail = vh - top - bot;
    int32_t step = 30;
    if (avail > 0 && n > 0 && (int32_t)n * step > avail)
        step = avail / (int32_t)n;
    if (step < 1) step = 1;
    int32_t h = step >= 30 ? 24 : (step > 4 ? step - 4 : (step > 1 ? step - 1 : 1));
    int32_t total = n > 0 ? (int32_t)(n - 1u) * step + h : 0;
    int32_t y0 = top + (avail > total ? (avail - total) / 2 : 0);
    for (uint32_t i = 0; i < n && i < cap; ++i) {
        const char *label = id == RVN_SCREEN_DIALOGUE && dc
            ? m->dialogue_labels[i] : labels[id][i];
        if (id == RVN_SCREEN_MP_LOBBY && i == 0)
            label = m->mp_ruleset_idx == 1u ? "Start Versus" :
                    m->mp_ruleset_idx == 2u ? "Start Duel" : "Start Co-op";
        if (id == RVN_SCREEN_MP_LOBBY && i == 2)
            label = m->mp_ruleset_idx == 1u ? "Ruleset: Versus" :
                    m->mp_ruleset_idx == 2u ? "Ruleset: Duel/PK" : "Ruleset: Co-op";
        if (id == RVN_SCREEN_MP_LOBBY && m->mp_ruleset_idx == 2u && i == 4) label = "Back";
        if (id == RVN_SCREEN_EDITOR && i == 0 && m->editor_viewport_active) label = "Menu Mode";
        if (id >= RVN_SCREEN_ENDLESS_SETUP) label = endless_item_label(m, id, i, label);
        out[i] = (struct rvn_screen_item){
            .rect = { (vw - w) / 2, y0 + (int32_t)i * step, w, h },
            .tag = i, .enabled = 1,
        };
        if (id == RVN_SCREEN_MP_LOBBY && m->mp_ruleset_idx == 2u && i == 3u) {
            copy_str(out[i].label, sizeof out[i].label, "Duel Opt-In: ");
            if (!m->mp_duel_opt_in_mask) {
                copy_str(out[i].label, sizeof out[i].label, "Duel Opt-In: None");
            } else {
                int first = 1;
                /* Local multiplayer supports RVN_MP_SEATS (4) seats. */
                for (unsigned s = 0; s < RVN_MP_SEATS; ++s) {
                    if (!(m->mp_duel_opt_in_mask & (1u << s))) continue;
                    size_t len = strlen(out[i].label);
                    snprintf(out[i].label + len, sizeof out[i].label - len,
                             "%sP%u", first ? "" : ",", s + 1u);
                    first = 0;
                }
            }
        } else if (id == RVN_SCREEN_OPTIONS)
            format_option_label(out[i].label, sizeof out[i].label, &m->opts, i, label);
        else
            copy_str(out[i].label, sizeof out[i].label, label);
    }
    return n;
}
static int pop_or_main(struct rvn_screen_mgr *m)
{ return (m->depth > 1 ? rvn_screen_pop(m) : rvn_screen_replace(m, RVN_SCREEN_MAIN_MENU)) == 0; }

enum { TEXT_COLS = 10, TEXT_ROWS = 4, TEXT_DEL = 38, TEXT_OK = 39 };
static const char text_chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";

static void text_key_rect(const struct rvn_screen_mgr *m, uint32_t idx,
                          struct rvn_screen_rect *out)
{
    int32_t vw = m->viewport_w > 0 ? m->viewport_w : 640;
    int32_t vh = m->viewport_h > 0 ? m->viewport_h : 480;
    int32_t w = vw > 496 ? 480 : (vw >= 80 ? vw - 16 : vw);
    int32_t top = vh >= 160 ? 96 : vh / 3;
    int32_t h = vh - top;
    if (h > 152) {
        top += (h - 152) / 2;
        h = 152;
    }
    int32_t col = (int32_t)idx % TEXT_COLS, row = (int32_t)idx / TEXT_COLS;
    int32_t x = col * w / TEXT_COLS, y = row * h / TEXT_ROWS;
    int32_t cell_w = (col + 1) * w / TEXT_COLS - x;
    int32_t cell_h = (row + 1) * h / TEXT_ROWS - y;
    *out = (struct rvn_screen_rect){
        (vw - w) / 2 + x, top + y,
        cell_w > 8 ? cell_w - 3 : cell_w, cell_h > 8 ? cell_h - 3 : cell_h
    };
}

static int close_text_entry(struct rvn_screen_mgr *m)
{
    m->text_target = 0;
    return pop_or_main(m);
}

static void commit_text_entry(struct rvn_screen_mgr *m)
{
    if (m->text_len) {
        if (m->text_target == 1) {
            copy_str(m->mp_player_name, sizeof m->mp_player_name, m->text_buf);
            m->mp_player_name_edited = 1u;
        } else if (m->text_target == 2)
            copy_str(m->editor_save_name, sizeof m->editor_save_name, m->text_buf);
    }
    close_text_entry(m);
}

int rvn_screen_text_input(struct rvn_screen_mgr *m, char ch)
{
    if (!m) return -1;
    if (rvn_screen_current(m) != RVN_SCREEN_TEXT_ENTRY) return 0;
    if (ch == '\r' || ch == '\n') {
        commit_text_entry(m);
    } else if (ch == '\b' || ch == 127) {
        if (m->text_len) m->text_buf[--m->text_len] = '\0';
    } else if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
               (ch >= '0' && ch <= '9') || ch == '_' || ch == '-') {
        if (m->text_len < RVN_SCREEN_TEXT_CAP - 1u) {
            m->text_buf[m->text_len++] = ch;
            m->text_buf[m->text_len] = '\0';
        }
    } else {
        return 0;
    }
    return 1;
}

static void apply_text_key(struct rvn_screen_mgr *m, uint32_t key)
{
    if (key == TEXT_OK) commit_text_entry(m);
    else if (key == TEXT_DEL) rvn_screen_text_input(m, '\b');
    else if (key < TEXT_DEL) rvn_screen_text_input(m, text_chars[key]);
}

static int start_text_entry(struct rvn_screen_mgr *m, uint8_t target,
                            const char *prompt, const char *name)
{
    if (rvn_screen_push(m, RVN_SCREEN_TEXT_ENTRY) != 0) return 0;
    m->text_target = target;
    copy_str(m->text_prompt, sizeof m->text_prompt, prompt);
    copy_str(m->text_buf, sizeof m->text_buf, name);
    m->text_len = (uint32_t)strlen(m->text_buf);
    m->text_cursor = 0;
    return 1;
}

static uint8_t step_vol(uint8_t v)
{ return v >= 100u ? 0u : (uint8_t)(v + 20u > 100u ? 100u : v + 20u); }
static int activate_focused(struct rvn_screen_mgr *m, uint8_t seat)
{
    enum rvn_screen_id id = rvn_screen_current(m);
    uint32_t n = rvn_screen_items(m, NULL, 0), f = n ? (m->focus[m->depth - 1] % n) : 0;
    switch (id) {
    case RVN_SCREEN_STARTUP: return rvn_screen_replace(m, RVN_SCREEN_MAIN_MENU) == 0;
    case RVN_SCREEN_MAIN_MENU: {
        static const enum rvn_screen_id targets[] = { RVN_SCREEN_NEW_GAME, RVN_SCREEN_LOAD_SAVE,
            RVN_SCREEN_MP_LOBBY, RVN_SCREEN_EDITOR, RVN_SCREEN_OPTIONS, RVN_SCREEN_CREDITS, RVN_SCREEN_CONFIRM };
        if (f == 1) m->save_mode = 0;
        return rvn_screen_push(m, targets[f]) == 0;
    }
    case RVN_SCREEN_NEW_GAME:
        return f ? pop_or_main(m) : rvn_screen_replace(m, RVN_SCREEN_LOADING) == 0;
    case RVN_SCREEN_MP_LOBBY:
        if (f == 0) {
            m->mp_start_requested = 1u;
            return rvn_screen_replace(m, RVN_SCREEN_LOADING) == 0;
        }
        if (f == 1) return start_text_entry(m, 1, "Player Name", m->mp_player_name);
        if (f == 2) {
            m->mp_ruleset_idx = (uint8_t)((m->mp_ruleset_idx + 1u) % 3u);
            if (m->mp_ruleset_idx == 2u) m->mp_duel_opt_in_mask = 0u;
            ++m->transitions;
            return 1;
        }
        if (m->mp_ruleset_idx == 2u && f == 3u) {
            if (seat >= RVN_MP_SEATS) return 0;
            m->mp_duel_opt_in_mask ^= (uint8_t)(1u << seat);
            ++m->transitions;
            return 1;
        }
        return pop_or_main(m);
    case RVN_SCREEN_LOAD_SAVE:
        if (f == 4) return pop_or_main(m);
        m->selected_slot = f;
        return m->save_mode ? pop_or_main(m) : rvn_screen_replace(m, RVN_SCREEN_LOADING) == 0;
    case RVN_SCREEN_OPTIONS:
        if (f == 0) m->opts.master_vol = step_vol(m->opts.master_vol);
        else if (f == 1) m->opts.music_vol = step_vol(m->opts.music_vol);
        else if (f == 2) m->opts.backend_sw ^= 1;
        else if (f == 3) m->opts.show_fps ^= 1;
        else if (f == 4) {
            switch (m->opts.gamma_x100) {
            case 80u: m->opts.gamma_x100 = 100u; break;
            case 100u: m->opts.gamma_x100 = 120u; break;
            case 120u: m->opts.gamma_x100 = 140u; break;
            case 140u: m->opts.gamma_x100 = 80u; break;
            default: m->opts.gamma_x100 = 100u; break;
            }
        }
        else if (f == 5) m->opts.violence_level = (uint8_t)((m->opts.violence_level + 1u) % 4u);
        else if (f == 6) m->opts.enhanced_gfx ^= 1u;
        else return pop_or_main(m);
        ++m->transitions; return 1;
    case RVN_SCREEN_LOADING: return rvn_screen_replace(m, RVN_SCREEN_GAMEPLAY) == 0;
    case RVN_SCREEN_PAUSE: {
        static const enum rvn_screen_id targets[] = {
            [1] = RVN_SCREEN_INVENTORY, [2] = RVN_SCREEN_SPELLS, [3] = RVN_SCREEN_MAP,
            [6] = RVN_SCREEN_OPTIONS, [8] = RVN_SCREEN_CONFIRM,
        };
        if (f == 0) return pop_or_main(m);
        if (f == 4 || f == 5) { m->save_mode = (f == 4); return rvn_screen_push(m, RVN_SCREEN_LOAD_SAVE) == 0; }
        if (f == 7) return rvn_screen_replace(m, RVN_SCREEN_MAIN_MENU) == 0;
        return rvn_screen_push(m, targets[f]) == 0;
    }
    case RVN_SCREEN_INVENTORY: case RVN_SCREEN_SPELLS: case RVN_SCREEN_SHOP:
        if (f + 1 == n) return pop_or_main(m);
        ++m->transitions; return 1;
    case RVN_SCREEN_DIALOGUE: if (m->dialogue_choice_count) m->selected_slot = f;
        return pop_or_main(m);
    case RVN_SCREEN_EDITOR:
        if (f == 0) { m->editor_viewport_active ^= 1; rvn_screen_sync_input_ctx(m); ++m->transitions; return 1; }
        if (f == 1) return start_text_entry(m, 2, "Save Module As", m->editor_save_name);
        if (f == 2) {
            m->editor_playtest_requested = 1;
            ++m->transitions;
            return 1;
        }
        return pop_or_main(m);
    case RVN_SCREEN_TEXT_ENTRY: return close_text_entry(m);
    case RVN_SCREEN_CONFIRM:
        if (f == 0) { m->should_quit = 1; return rvn_screen_replace(m, RVN_SCREEN_QUIT) == 0; }
        return pop_or_main(m);
    case RVN_SCREEN_CREDITS: case RVN_SCREEN_MAP: case RVN_SCREEN_ERROR: return pop_or_main(m);
    case RVN_SCREEN_ENDLESS_SETUP: {
        static const enum rvn_screen_id targets[] = {
            RVN_SCREEN_ENDLESS_ALTAR, RVN_SCREEN_ENDLESS_STASH, RVN_SCREEN_ENDLESS_MASTERY,
            RVN_SCREEN_ENDLESS_CHALLENGE, RVN_SCREEN_ENDLESS_FALLEN,
        };
        if (f + 1u == n) return pop_or_main(m);
        if (f >= 4u) return rvn_screen_push(m, targets[f - 4u]) == 0;
        if (f == 0) m->endless_enabled ^= 1u;
        else if (f == 1) m->endless_hardcore ^= 1u;
        else if (f == 2) m->endless_tier = (uint8_t)((m->endless_tier + 1u) % 3u);
        else m->endless_players_idx = (uint8_t)((m->endless_players_idx + 1u) % 8u);
        ++m->transitions;
        return 1;
    }
    case RVN_SCREEN_ENDLESS_ALTAR: case RVN_SCREEN_ENDLESS_STASH:
    case RVN_SCREEN_ENDLESS_MASTERY: case RVN_SCREEN_ENDLESS_CHALLENGE:
    case RVN_SCREEN_ENDLESS_FALLEN:
        if (f + 1u == n) return pop_or_main(m);
        if (id == RVN_SCREEN_ENDLESS_STASH && f == 0) m->endless_stash_hc ^= 1u;
        if (id == RVN_SCREEN_ENDLESS_CHALLENGE && f == 0)
            m->endless_challenge_obj = (uint8_t)((m->endless_challenge_obj + 1u) % 4u);
        ++m->transitions;
        return 1;
    default: return 0;
    }
}

int rvn_screen_handle_cmd(struct rvn_screen_mgr *m, const struct rvn_cmd *cmd)
{
    if (!m || !cmd || !m->depth || m->depth > RVN_SCREEN_STACK_MAX) return -1;

    int id = rvn_screen_current(m);
    int press = cmd->edge == RVN_EDGE_PRESS;
    int pause = cmd->action == RVN_ACT_PAUSE;
    int back = cmd->action == RVN_ACT_MENU_BACK;
    if (id == RVN_SCREEN_TEXT_ENTRY) {
        if (press && cmd->action == RVN_ACT_MENU_CONFIRM) {
            apply_text_key(m, m->text_cursor % RVN_SCREEN_KB_KEYS);
            return 1;
        }
        if (press && (back || pause)) return close_text_entry(m);
        int horizontal = cmd->action == RVN_ACT_MOVE_X;
        if (!horizontal && cmd->action != RVN_ACT_MOVE_Y) return 0;
        int8_t *latch = horizontal ? &m->stick_latch_x : &m->stick_latch;
        int value = cmd->value;
        if (cmd->edge == RVN_EDGE_RELEASE || (value > -4000 && value < 4000)) {
            *latch = 0;
            return 0;
        }
        int dir = value > 0 ? 1 : -1;
        if (cmd->edge == RVN_EDGE_HOLD &&
            ((value >= -8000 && value <= 8000) || *latch == dir)) return 0;
        *latch = (int8_t)dir;
        int idx = (int)(m->text_cursor % RVN_SCREEN_KB_KEYS);
        if (horizontal)
            idx = idx / TEXT_COLS * TEXT_COLS + (idx % TEXT_COLS + TEXT_COLS + dir) % TEXT_COLS;
        else
            idx = (idx + TEXT_COLS * TEXT_ROWS + dir * TEXT_COLS) % (TEXT_COLS * TEXT_ROWS);
        m->text_cursor = (uint32_t)idx;
        return 1;
    }
    if (id == RVN_SCREEN_GAMEPLAY) {
        if (!press || !pause) return 0;
        return rvn_screen_push(m, RVN_SCREEN_PAUSE) == 0;
    }
    if (id == RVN_SCREEN_EDITOR && m->editor_viewport_active) {
        if (!press || (!pause && !back)) return 0;
        m->editor_viewport_active = 0;
        rvn_screen_sync_input_ctx(m);
        ++m->transitions;
        return 1;
    }
    if (press && cmd->action == RVN_ACT_MENU_CONFIRM) return activate_focused(m, cmd->seat);
    if (press && (back || pause)) {
        if (m->depth > 1) return rvn_screen_pop(m) == 0;
        if (id == RVN_SCREEN_MAIN_MENU) return rvn_screen_push(m, RVN_SCREEN_CONFIRM) == 0;
        if (id == RVN_SCREEN_ERROR) return rvn_screen_replace(m, RVN_SCREEN_MAIN_MENU) == 0;
        return 0;
    }
    if (id == RVN_SCREEN_OPTIONS && cmd->action == RVN_ACT_MOVE_X) {
        int value = cmd->value;
        int hold = cmd->edge == RVN_EDGE_HOLD;
        if (cmd->edge == RVN_EDGE_RELEASE || !value || (hold && value > -4000 && value < 4000)) {
            m->stick_latch_x = 0;
            return 0;
        }
        int dir = value > 0 ? 1 : -1;
        if (hold && ((value >= -8000 && value <= 8000) || m->stick_latch_x == dir)) return 0;
        m->stick_latch_x = (int8_t)dir;
        uint32_t focus = m->focus[m->depth - 1u];
        if (focus == 0u || focus == 1u) {
            uint8_t *vol = focus == 0u ? &m->opts.master_vol : &m->opts.music_vol;
            int next = (int)*vol + dir * 10;
            *vol = (uint8_t)(next < 0 ? 0 : next > 100 ? 100 : next);
        } else if (focus == 4u) {
            int next = (int)m->opts.gamma_x100 + dir * 10;
            m->opts.gamma_x100 = (uint8_t)(next < 60 ? 60 : next > 180 ? 180 : next);
        } else if (focus == 5u) {
            int next = (int)m->opts.violence_level + dir;
            m->opts.violence_level = (uint8_t)(next < 0 ? 0 : next > 3 ? 3 : next);
        } else if (focus == 6u) {
            m->opts.enhanced_gfx ^= 1u;
        } else {
            return 0;
        }
        return 1;
    }
    if (cmd->action != RVN_ACT_MOVE_Y) return 0;

    int value = cmd->value;
    int hold = cmd->edge == RVN_EDGE_HOLD;
    if (cmd->edge == RVN_EDGE_RELEASE || !value || (hold && value > -4000 && value < 4000)) {
        m->stick_latch = 0;
        return 0;
    }
    int dir = value > 0 ? 1 : -1;
    if (hold && ((value >= -8000 && value <= 8000) || m->stick_latch == dir)) return 0;
    uint32_t n = rvn_screen_items(m, NULL, 0);
    if (!n) return 0;
    m->stick_latch = (int8_t)dir;
    uint32_t f = m->focus[m->depth - 1u] % n;
    m->focus[m->depth - 1u] = dir > 0 ? (f + 1u) % n : (f + n - 1u) % n;
    return 1;
}
int rvn_screen_handle_pointer(struct rvn_screen_mgr *m, int32_t x, int32_t y,
                              enum rvn_dev_kind kind, int pressed) {
    if (!m || !m->depth || m->depth > RVN_SCREEN_STACK_MAX) return -1;
    if (rvn_screen_is_gameplay_ctx(m)) return 0;
    int64_t px = x, py = y;
    if (kind == RVN_DEV_TOUCH) {
        int32_t vw = m->viewport_w > 0 ? m->viewport_w : 640;
        int32_t vh = m->viewport_h > 0 ? m->viewport_h : 480;
        x = x < 0 ? 0 : (x > 32767 ? 32767 : x);
        y = y < 0 ? 0 : (y > 32767 ? 32767 : y);
        px = ((int64_t)x * vw) / 32768;
        py = ((int64_t)y * vh) / 32768;
    }
    if (rvn_screen_current(m) == RVN_SCREEN_TEXT_ENTRY) {
        for (uint32_t i = 0; i < RVN_SCREEN_KB_KEYS; ++i) {
            struct rvn_screen_rect r;
            text_key_rect(m, i, &r);
            if (px >= r.x && px < (int64_t)r.x + r.w &&
                py >= r.y && py < (int64_t)r.y + r.h) {
                m->text_cursor = i;
                if (pressed) apply_text_key(m, i);
                return 1;
            }
        }
        return 0;
    }
    struct rvn_screen_item items[RVN_SCREEN_MAX_ITEMS];
    uint32_t n = rvn_screen_items(m, items, RVN_SCREEN_MAX_ITEMS);
    if (n > RVN_SCREEN_MAX_ITEMS) n = RVN_SCREEN_MAX_ITEMS;
    for (uint32_t i = 0; i < n; ++i) {
        struct rvn_screen_rect r = items[i].rect;
        if (px >= r.x && px < (int64_t)r.x + r.w &&
            py >= r.y && py < (int64_t)r.y + r.h) {
            m->focus[m->depth - 1u] = i;
            return pressed ? activate_focused(m, 0) : 1;
        }
    }
    return 0;
}
int rvn_screen_draw(const struct rvn_screen_mgr *m, struct rvn_frame *fb,
                    const struct rvn_ui_font *font) {
    if (!m || !fb || !fb->px || !m->depth || m->depth > RVN_SCREEN_STACK_MAX) return -1;
    enum rvn_screen_id screen = m->stack[m->depth - 1u];
    rvn_ui_draw_rect(fb, 0, 0, (int32_t)fb->w, (int32_t)fb->h, 20, 20, 28, 220);
    if (screen == RVN_SCREEN_TEXT_ENTRY) {
        struct rvn_screen_rect first, last;
        text_key_rect(m, 0, &first);
        text_key_rect(m, TEXT_COLS - 1, &last);
        int32_t box_h = first.y >= 72 ? 30 : first.y / 2;
        int32_t box_y = first.y >= 72 ? first.y - 42 : first.y - box_h;
        rvn_ui_draw_rect(fb, first.x, box_y, last.x + last.w - first.x, box_h,
                         44, 44, 44, 255);
        if (font) {
            int32_t prompt_y = box_y >= 24 ? box_y - 24 : 0;
            rvn_ui_draw_text(fb, font, first.x, prompt_y, 255, 255, 255, m->text_prompt);
            rvn_ui_draw_text(fb, font, first.x + 4, box_y + 4, 255, 255, 255, m->text_buf);
        }
        for (uint32_t i = 0; i < RVN_SCREEN_KB_KEYS; ++i) {
            struct rvn_screen_rect r;
            text_key_rect(m, i, &r);
            uint8_t shade = i == m->text_cursor ? 88 : 44;
            rvn_ui_draw_rect(fb, r.x, r.y, r.w, r.h, shade, shade, shade, 255);
            if (font && r.w > 0 && r.h > 0) {
                char glyph[] = { i < TEXT_DEL ? text_chars[i] : '\0', '\0' };
                const char *label = i == TEXT_DEL ? "DEL" : (i == TEXT_OK ? "OK" : glyph);
                rvn_ui_draw_text(fb, font, r.x + 4, r.y + 4, 255, 255, 255, label);
            }
        }
        return 0;
    }
    struct rvn_screen_item items[RVN_SCREEN_MAX_ITEMS];
    uint32_t n = rvn_screen_items(m, items, RVN_SCREEN_MAX_ITEMS);
    if (n > RVN_SCREEN_MAX_ITEMS) n = RVN_SCREEN_MAX_ITEMS;
    if (font) rvn_ui_draw_text(fb, font, 16, 12, 255, 255, 255, rvn_screen_name(screen));
    uint32_t focus = n ? (m->focus[m->depth - 1u] % n) : 0u;
    for (uint32_t i = 0; i < n; ++i) {
        struct rvn_screen_rect r = items[i].rect;
        uint8_t shade = i == focus ? 88 : 44;
        rvn_ui_draw_rect(fb, r.x, r.y, r.w, r.h, shade, shade, shade, 255);
        if (font) rvn_ui_draw_text(fb, font, r.x + 4, r.y + 4, 255, 255, 255, items[i].label);
    }
    if (font && screen == RVN_SCREEN_ERROR)
        rvn_ui_draw_text(fb, font, 16, 28, 255, 160, 160, m->error_msg);
    return 0;
}

static void hash_screen_text(struct rvn_hash *h, const char *s, size_t cap) {
    const char *end = memchr(s, '\0', cap);
    size_t len = end ? (size_t)(end - s) : cap;
    rvn_hash_u32(h, (uint32_t)len);
    rvn_hash_bytes(h, s, len);
}

void rvn_screen_hash(const struct rvn_screen_mgr *m, struct rvn_hash *h) {
    if (!m || !h) return;

    uint32_t d = m->depth <= RVN_SCREEN_STACK_MAX ? m->depth : RVN_SCREEN_STACK_MAX;
    rvn_hash_u32(h, d);
    for (uint32_t i = 0; i < d; ++i) {
        rvn_hash_u32(h, (uint32_t)m->stack[i]);
        rvn_hash_u32(h, m->focus[i]);
    }

    rvn_hash_u32(h, (uint32_t)m->viewport_w);
    rvn_hash_u32(h, (uint32_t)m->viewport_h);
    rvn_hash_u32(h, (uint32_t)m->save_mode);
    rvn_hash_u32(h, (uint32_t)m->editor_viewport_active);
    rvn_hash_u32(h, (uint32_t)m->should_quit);
    rvn_hash_u32(h, (uint32_t)(int32_t)m->stick_latch);
    rvn_hash_u32(h, (uint32_t)(int32_t)m->stick_latch_x);
    rvn_hash_u32(h, m->text_target);
    rvn_hash_u32(h, m->mp_ruleset_idx);
    rvn_hash_u32(h, m->editor_playtest_requested);
    rvn_hash_u32(h, m->text_len);
    rvn_hash_u32(h, m->text_cursor);
    hash_screen_text(h, m->text_prompt, sizeof m->text_prompt);
    hash_screen_text(h, m->text_buf, sizeof m->text_buf);
    hash_screen_text(h, m->mp_player_name, sizeof m->mp_player_name);
    hash_screen_text(h, m->editor_save_name, sizeof m->editor_save_name);
    rvn_hash_u32(h, m->selected_slot);

    uint32_t dc = m->dialogue_choice_count <= 8u ? m->dialogue_choice_count : 8u;
    rvn_hash_u32(h, dc);
    for (uint32_t i = 0; i < dc; ++i)
        hash_screen_text(h, m->dialogue_labels[i], sizeof m->dialogue_labels[i]);
    hash_screen_text(h, m->error_msg, sizeof m->error_msg);

    rvn_hash_u32(h, m->opts.master_vol);
    rvn_hash_u32(h, m->opts.music_vol);
    rvn_hash_u32(h, m->opts.backend_sw);
    rvn_hash_u32(h, m->opts.show_fps);
    rvn_hash_u32(h, m->opts.gamma_x100);
    rvn_hash_u32(h, m->opts.violence_level);
    rvn_hash_u32(h, m->opts.enhanced_gfx);
    rvn_hash_u64(h, m->transitions);
    enum rvn_screen_id id = rvn_screen_current(m);
    if (id >= RVN_SCREEN_ENDLESS_SETUP && id < RVN_SCREEN_COUNT) {
        rvn_hash_u32(h, m->endless_enabled);
        rvn_hash_u32(h, m->endless_hardcore);
        rvn_hash_u32(h, m->endless_tier);
        rvn_hash_u32(h, m->endless_players_idx);
        rvn_hash_u32(h, m->endless_stash_hc);
        rvn_hash_u32(h, m->endless_challenge_obj);
    }
}

uint64_t rvn_screen_digest(const struct rvn_screen_mgr *m) {
    struct rvn_hash h;
    rvn_hash_init(&h);
    rvn_screen_hash(m, &h);
    return rvn_hash_digest(&h);
}
