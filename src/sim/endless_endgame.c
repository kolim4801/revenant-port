/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/endless_internal.h"
#include "sim/endless.h"

#include <stdlib.h>
#include <string.h>

#define E(name) RVN_ENDLESS_ERR_##name

uint64_t rvn_endless_xp_for_level(uint32_t level)
{
    if (level > RVN_ENDLESS_MAX_LEVEL) level = RVN_ENDLESS_MAX_LEVEL;
    uint64_t xp = 0, step = 0;
    for (uint32_t i = 2; i <= level; ++i) {
        uint64_t offset = i - 1u;
        /* With at most 69 exponential steps, both products fit in uint64_t. */
        step = i <= 30 ? 1000u * offset * offset : step * 114u / 100u + 250000u;
        xp += step;
    }
    return xp;
}

enum rvn_endless_err rvn_endless_grant_xp(struct rvn_endless_char *ch,
    uint64_t xp_delta, uint64_t *out_applied_xp)
{
    if (!ch) return E(ARG);
    if (ch->version != RVN_ENDLESS_SIM_COMPAT_VERSION) return E(VERSION_MISMATCH);
    if (ch->hc_dead) return E(HC_DEAD);
    if (!ch->level || ch->level > RVN_ENDLESS_MAX_LEVEL) return E(ARG);

    uint64_t cap_xp = rvn_endless_xp_for_level(RVN_ENDLESS_MAX_LEVEL);
    uint64_t applied = 0;
    if (ch->level == RVN_ENDLESS_MAX_LEVEL || ch->xp >= cap_xp) {
        ch->xp = cap_xp;
        ch->level = RVN_ENDLESS_MAX_LEVEL;
    } else {
        uint64_t headroom = cap_xp - ch->xp;
        applied = xp_delta > headroom ? headroom : xp_delta;
        ch->xp += applied;
        while (ch->level < RVN_ENDLESS_MAX_LEVEL &&
               ch->xp >= rvn_endless_xp_for_level(ch->level + 1u))
            ++ch->level;
    }
    if (out_applied_xp) *out_applied_xp = applied;
    return RVN_ENDLESS_OK;
}

#define NODE(slot, path, name) {slot, RVN_EMASTERY_##path, RVN_ENDLESS_MASTERY_MAX_RANK, name}
#define CAPSTONE(path, name) {15, RVN_EMASTERY_##path, 3, name}

static const struct rvn_endless_mastery_node_info
mastery_nodes[RVN_ARCH_COUNT][RVN_ENDLESS_MAX_MASTERY] = {
    [RVN_ARCH_LOCKE] = {
        NODE(0, DUELIST, "Executioner's Cut"),
        NODE(1, DUELIST, "Open Wound"),
        NODE(2, DUELIST, "Pit Fighter"),
        NODE(3, BRUISER, "Iron Guard"),
        NODE(4, BRUISER, "Shield Retort"),
        NODE(5, BRUISER, "Defiant Stance"),
        NODE(6, SPELLSWORD, "Runed Edge"),
        NODE(7, SPELLSWORD, "Hex Riposte"),
        NODE(8, SPELLSWORD, "Spellbound Assault"),
        NODE(9, CHAIN_CASTER, "Forked Flame"),
        NODE(10, CHAIN_CASTER, "Storm Wake"),
        NODE(11, CHAIN_CASTER, "Ash Ward"),
        NODE(12, SUMMONER, "Grave Pact"),
        NODE(13, SUMMONER, "Wraith Escort"),
        NODE(14, SUMMONER, "Grave Sentinel"),
        CAPSTONE(DUELIST, "Vengeance")
    },
    [RVN_ARCH_NAVARRO] = {
        NODE(0, DUELIST, "Soldier's Coup"),
        NODE(1, DUELIST, "Notched Steel"),
        NODE(2, DUELIST, "Measured Strike"),
        NODE(3, BRUISER, "Shield Drill"),
        NODE(4, BRUISER, "Brace and Counter"),
        NODE(5, BRUISER, "Veteran's Armor"),
        NODE(6, SPELLSWORD, "Inscribed Blade"),
        NODE(7, SPELLSWORD, "Warded Advance"),
        NODE(8, SPELLSWORD, "Battle Cant"),
        NODE(9, CHAIN_CASTER, "Siege Spark"),
        NODE(10, CHAIN_CASTER, "Rolling Thunder"),
        NODE(11, CHAIN_CASTER, "Bastion Ward"),
        NODE(12, SUMMONER, "Call Reinforcements"),
        NODE(13, SUMMONER, "Banner Guard"),
        NODE(14, SUMMONER, "Shield Attendant"),
        CAPSTONE(BRUISER, "Last Stand")
    },
    [RVN_ARCH_MORGANNA] = {
        NODE(0, DUELIST, "Witch's Mercy"),
        NODE(1, DUELIST, "Blood Hex"),
        NODE(2, DUELIST, "Thorn Edge"),
        NODE(3, BRUISER, "Mirror Ward"),
        NODE(4, BRUISER, "Rebounding Curse"),
        NODE(5, BRUISER, "Obsidian Mantle"),
        NODE(6, SPELLSWORD, "Spell Thread"),
        NODE(7, SPELLSWORD, "Moonlit Blade"),
        NODE(8, SPELLSWORD, "Woven Hex"),
        NODE(9, CHAIN_CASTER, "Arc Cascade"),
        NODE(10, CHAIN_CASTER, "Wildfire"),
        NODE(11, CHAIN_CASTER, "Elemental Veil"),
        NODE(12, SUMMONER, "Familiar Bond"),
        NODE(13, SUMMONER, "Spirit Circle"),
        NODE(14, SUMMONER, "Coven Guardian"),
        CAPSTONE(CHAIN_CASTER, "Tempest Conduit")
    },
    [RVN_ARCH_BAYNE] = {
        NODE(0, DUELIST, "Predator's Finish"),
        NODE(1, DUELIST, "Rending Bite"),
        NODE(2, DUELIST, "Blood Trail"),
        NODE(3, BRUISER, "Ironhide"),
        NODE(4, BRUISER, "Cornered Fury"),
        NODE(5, BRUISER, "Thick Pelt"),
        NODE(6, SPELLSWORD, "Fang Sigil"),
        NODE(7, SPELLSWORD, "Runic Pounce"),
        NODE(8, SPELLSWORD, "Primal Rhythm"),
        NODE(9, CHAIN_CASTER, "Lightning Howl"),
        NODE(10, CHAIN_CASTER, "Frost Trail"),
        NODE(11, CHAIN_CASTER, "Storm Hide"),
        NODE(12, SUMMONER, "Pack Call"),
        NODE(13, SUMMONER, "Hunting Bond"),
        NODE(14, SUMMONER, "Den Guardian"),
        CAPSTONE(SUMMONER, "Pack Alpha")
    }
};

#undef CAPSTONE
#undef NODE

const struct rvn_endless_mastery_node_info *rvn_endless_mastery_node_meta(
    enum rvn_endless_archetype arch, uint8_t slot)
{
    if ((unsigned)arch >= RVN_ARCH_COUNT || slot >= RVN_ENDLESS_MAX_MASTERY)
        return NULL;
    return &mastery_nodes[arch][slot];
}

uint32_t rvn_endless_mastery_points_available(const struct rvn_endless_char *ch)
{
    if (!ch || ch->level <= 1) return 0;
    uint32_t level = ch->level > RVN_ENDLESS_MAX_LEVEL ? RVN_ENDLESS_MAX_LEVEL : ch->level;
    uint32_t earned = level - 1u;
    uint32_t spent = 0;
    for (size_t i = 0; i < RVN_ENDLESS_MAX_MASTERY; ++i)
        spent += ch->mastery_ranks[i];
    return spent < earned ? earned - spent : 0;
}

enum rvn_endless_err rvn_endless_mastery_allocate(struct rvn_endless_char *ch,
    uint8_t slot, uint8_t ranks)
{
    if (!ch) return E(ARG);
    if (ch->hc_dead) return E(HC_DEAD);
    const struct rvn_endless_mastery_node_info *node =
        rvn_endless_mastery_node_meta(ch->archetype, slot);
    if (!node || !ranks) return E(ARG);
    if (ch->mastery_ranks[slot] + ranks > node->max_rank) return E(LIMIT);
    if (ranks > rvn_endless_mastery_points_available(ch)) return E(COST);
    ch->mastery_ranks[slot] += ranks;
    return RVN_ENDLESS_OK;
}

void rvn_endless_mastery_bonuses(const struct rvn_endless_char *ch,
    struct rvn_endless_mastery_bonus *out)
{
    if (!out) return;
    *out = (struct rvn_endless_mastery_bonus){0};
    if (!ch || ch->archetype >= RVN_ARCH_COUNT) return;

    for (size_t i = 0; i < RVN_ENDLESS_MAX_MASTERY; ++i) {
        const struct rvn_endless_mastery_node_info *node = &mastery_nodes[ch->archetype][i];
        int32_t rank = ch->mastery_ranks[i];
        if (!rank) continue;
        out->active_paths_mask |= 1u << node->path;
        switch (node->path) {
        case RVN_EMASTERY_DUELIST:
            out->melee_finisher_pct += 2 * rank;
            out->bleed_pct += rank;
            break;
        case RVN_EMASTERY_BRUISER:
            out->block_counter_pct += 2 * rank;
            out->armor_pct += rank;
            break;
        case RVN_EMASTERY_SPELLSWORD:
            out->combo_weave_pct += 2 * rank;
            break;
        case RVN_EMASTERY_CHAIN_CASTER:
            out->spell_chain_pct += 2 * rank;
            out->all_resist_pct += rank;
            break;
        case RVN_EMASTERY_SUMMONER:
            out->summon_power_pct += 2 * rank;
            break;
        }
    }
}

static int published(enum rvn_endless_err err)
{
    return err == RVN_ENDLESS_OK || err == E(COMMITTED_RECOVERY);
}

enum rvn_endless_err rvn_endless_respec(const char *save_root_opt,
    struct rvn_endless_session *s_opt, struct rvn_endless_char *ch)
{
    if (!ch) return E(ARG);
    if (ch->hc_dead) return E(HC_DEAD);
    if (!ch->respec_tokens) return E(COST);

    int standard_session = s_opt && !s_opt->is_ranked;
    int has_root = save_root_opt && *save_root_opt;
    if (standard_session && !has_root) return E(ARG);

    struct rvn_endless_char *next_ch = malloc(sizeof *next_ch);
    if (!next_ch) return E(OOM);
    *next_ch = *ch;
    --next_ch->respec_tokens;
    memset(next_ch->mastery_ranks, 0, sizeof next_ch->mastery_ranks);

    enum rvn_endless_err err = RVN_ENDLESS_OK;
    if (standard_session) {
        struct rvn_endless_session *next_session = malloc(sizeof *next_session);
        if (next_session) {
            *next_session = *s_opt;
            err = rvn_endless_session_commit_claim(save_root_opt, next_session, next_ch, 1);
            if (published(err)) *s_opt = *next_session;
            free(next_session);
        } else {
            err = E(OOM);
        }
    } else if (has_root && !s_opt) {
        err = rvn_endless_char_save(save_root_opt, next_ch);
    }
    if (published(err)) *ch = *next_ch;
    free(next_ch);
    return err;
}

uint8_t rvn_endless_effective_players(uint8_t active_seat_count,
    uint8_t requested_players_n)
{
    if (active_seat_count > 1)
        return active_seat_count > RVN_ENDLESS_MAX_SEATS
            ? RVN_ENDLESS_MAX_SEATS : active_seat_count;
    if (!requested_players_n) return 1;
    return requested_players_n > RVN_ENDLESS_SOLO_PLAYERS_MAX
        ? RVN_ENDLESS_SOLO_PLAYERS_MAX : requested_players_n;
}

static int valid_players_n(uint8_t players_n)
{
    return players_n >= 1 && players_n <= RVN_ENDLESS_SOLO_PLAYERS_MAX;
}

enum rvn_endless_err rvn_endless_players_scaling(uint8_t players_n,
    struct rvn_endless_players_scaling *out)
{
    static const int32_t no_drop[RVN_ENDLESS_SOLO_PLAYERS_MAX] =
        {62, 38, 24, 15, 9, 5, 2, 0};
    if (!out || !valid_players_n(players_n)) return E(ARG);
    int32_t scale = 100 + 50 * (players_n - 1);
    *out = (struct rvn_endless_players_scaling){
        .effective_players = players_n,
        .monster_hp_pct = scale,
        .xp_pct = scale,
        .no_drop_pct = no_drop[players_n - 1]
    };
    return RVN_ENDLESS_OK;
}

#define PLAYERS_CMD_TAG UINT32_C(0x504C5900)

uint32_t rvn_endless_encode_players_cmd(uint8_t players_n)
{
    return valid_players_n(players_n) ? PLAYERS_CMD_TAG | (uint32_t)players_n : 0;
}

int rvn_endless_decode_players_cmd(uint32_t encoded_cmd, uint8_t *out_players_n)
{
    uint8_t players_n = (uint8_t)encoded_cmd;
    if ((encoded_cmd & UINT32_C(0xFFFFFF00)) != PLAYERS_CMD_TAG ||
        !valid_players_n(players_n))
        return 0;
    if (out_players_n) *out_players_n = players_n;
    return 1;
}

enum rvn_endless_err rvn_endless_fallen_load(const char *save_root,
    struct rvn_endless_fallen_entry **out_entries, size_t *out_count)
{
    return rvn_endless_fallen_read_all(save_root, out_entries, out_count);
}

static void copy_fallen_text(char dest[RVN_ENDLESS_NAME_CAP], const char *src)
{
    size_t i = 0;
    for (; i < RVN_ENDLESS_NAME_CAP - 1u && src[i]; ++i)
        dest[i] = src[i];
    dest[i] = '\0';
}

static void transfer_corpse_bag(struct rvn_endless_char *victim,
    struct rvn_endless_char *recipients, size_t recipient_count)
{
    size_t item = 0;
    for (size_t i = 0; i < recipient_count && item < victim->bag_count; ++i) {
        struct rvn_endless_char *recipient = &recipients[i];
        while (recipient->bag_count < RVN_ENDLESS_CHAR_BAG_CAP && item < victim->bag_count)
            recipient->bag[recipient->bag_count++] = victim->bag[item++];
    }
    memset(victim->bag, 0, sizeof victim->bag);
    victim->bag_count = 0;
}

enum rvn_endless_err rvn_endless_hc_kill(const char *save_root,
    struct rvn_endless_session *s_opt, struct rvn_endless_char *victim,
    struct rvn_endless_char *recipients, size_t recipient_count,
    int allow_corpse_loot, uint64_t death_tick, const char *cause)
{
    if (!save_root || !*save_root || !victim || (recipient_count && !recipients))
        return E(ARG);
    if (recipient_count >= RVN_ENDLESS_MAX_SEATS) return E(LIMIT);
    if (victim->is_hardcore != 1) return E(MODE_MISMATCH);
    if (victim->hc_dead) return E(HC_DEAD);
    if (victim->bag_count > RVN_ENDLESS_CHAR_BAG_CAP) return E(ARG);

    size_t free_slots = 0;
    for (size_t i = 0; i < recipient_count; ++i) {
        const struct rvn_endless_char *recipient = &recipients[i];
        if (recipient->is_hardcore != 1) return E(MODE_MISMATCH);
        if (recipient->hc_dead) return E(HC_DEAD);
        if (recipient->char_id == victim->char_id ||
            recipient->bag_count > RVN_ENDLESS_CHAR_BAG_CAP)
            return E(ARG);
        for (size_t j = 0; j < i; ++j)
            if (recipient->char_id == recipients[j].char_id) return E(ARG);
        free_slots += RVN_ENDLESS_CHAR_BAG_CAP - recipient->bag_count;
    }
    int transfer = allow_corpse_loot && recipient_count;
    if (transfer && free_slots < victim->bag_count) return E(NO_SPACE);

    struct rvn_endless_char *next_victim = malloc((1u + recipient_count) * sizeof *next_victim);
    if (!next_victim) return E(OOM);
    struct rvn_endless_char *next_recipients = recipient_count ? next_victim + 1 : NULL;
    *next_victim = *victim;
    if (recipient_count)
        memcpy(next_recipients, recipients, recipient_count * sizeof *recipients);
    if (transfer) transfer_corpse_bag(next_victim, next_recipients, recipient_count);

    struct rvn_endless_fallen_entry entry = {
        .char_id = victim->char_id,
        .death_tick = death_tick,
        .xp = victim->xp,
        .level = victim->level,
        .archetype = victim->archetype,
        .ascension_tier = s_opt ? s_opt->ascension_tier : victim->unlocked_tier
    };
    copy_fallen_text(entry.name, victim->name);
    copy_fallen_text(entry.cause, cause ? cause : "slain");

    enum rvn_endless_err err = rvn_endless_hc_commit_tx(save_root, s_opt,
        next_victim, next_recipients, recipient_count, &entry);
    if (published(err)) {
        *victim = *next_victim;
        if (recipient_count)
            memcpy(recipients, next_recipients, recipient_count * sizeof *recipients);
    }
    free(next_victim);
    return err;
}
