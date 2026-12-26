/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_AI_H
#define RVN_AI_H

#include <stddef.h>
#include <stdint.h>

#include "core/core.h"

struct rvn_char_def;
struct rvn_walkmap;

/* Identifies the AI component. */
const char *rvn_ai_component(void);

enum { RVN_AI_MAX_PATROL = 8 };

/* Profile capability flags. */
enum rvn_ai_flags {
    RVN_AI_F_NONE = 0,
    RVN_AI_F_INFRAVISION = 1u << 0,
    RVN_AI_F_LIGHTBLIND = 1u << 1,
    RVN_AI_F_NOPARALYZE = 1u << 2,
    RVN_AI_F_HAS_MAGIC = 1u << 3
};

/* Current behavior of an agent. */
enum rvn_ai_state {
    RVN_AI_IDLE = 0,
    RVN_AI_PATROL,
    RVN_AI_ALERT,
    RVN_AI_PURSUE,
    RVN_AI_MELEE,
    RVN_AI_MAGIC,
    RVN_AI_BLOCK,
    RVN_AI_FLEE,
    RVN_AI_DEAD
};

/* Action requested for the current tick. */
enum rvn_ai_action {
    RVN_AI_ACT_NONE = 0,
    RVN_AI_ACT_MOVE,
    RVN_AI_ACT_MELEE,
    RVN_AI_ACT_MAGIC,
    RVN_AI_ACT_BLOCK,
    RVN_AI_ACT_FLEE
};

/* Perception and combat settings for a character. */
struct rvn_ai_profile {
    char name[48];
    int32_t sight_min, sight_max, sight_range, sight_angle;
    int32_t hear_min, hear_max, hear_range;
    int32_t combat_range, max_attack_range;
    int32_t attack_freq_min, attack_freq_max, magic_freq_min, magic_freq_max;
    int32_t block_chance, block_min_ticks, block_max_ticks;
    int32_t retreat_at_pct, retreat_for_ticks;
    uint32_t flags;
};

/* A point along a patrol route. */
struct rvn_ai_waypoint {
    int32_t x, y;
};

/* Persistent state for one AI-controlled character. */
struct rvn_ai_agent {
    struct rvn_ai_profile profile;
    enum rvn_ai_state state;
    int32_t x, y, z;
    uint8_t facing;
    int32_t hp, max_hp;
    uint32_t attack_cd, magic_cd, block_ticks, flee_ticks, alert_ticks;
    int32_t last_seen_x, last_seen_y;
    uint8_t has_last_seen;
    struct rvn_ai_waypoint patrol[RVN_AI_MAX_PATROL];
    uint8_t patrol_count, patrol_index;
};

/* Target observations supplied by the caller. */
struct rvn_ai_target {
    int32_t x, y, z;
    int32_t stealth;
    int32_t light_level;
    uint8_t has_los;
    uint8_t is_alive;
    uint8_t is_attacking;
    uint8_t noise_level;
};

/* Requested action, movement, and facing for one tick. */
struct rvn_ai_decision {
    enum rvn_ai_action action;
    int32_t move_dx, move_dy;
    uint8_t desired_facing;
};

/* Set default profile values. */
void rvn_ai_profile_defaults(struct rvn_ai_profile *p);

/* Populate a profile from the simulation's character catalog. */
void rvn_ai_profile_from_char_def(const struct rvn_char_def *def, struct rvn_ai_profile *out);

/* Test terrain occlusion between two points using a bounded walkmap ray. */
int rvn_ai_has_walkmap_los(const struct rvn_walkmap *wm,
                           int32_t x0, int32_t y0, int32_t z0,
                           int32_t x1, int32_t y1, int32_t z1);

/* Test retail sight and hearing thresholds for a target. */
int rvn_ai_retail_can_see(const struct rvn_char_def *def,
                          int32_t ax, int32_t ay, int32_t az, uint8_t face_256,
                          int32_t tx, int32_t ty, int32_t tz,
                          int32_t target_light_vis, int target_invisible,
                          const struct rvn_walkmap *wm_opt);
int rvn_ai_retail_can_hear(const struct rvn_char_def *def,
                           int32_t ax, int32_t ay, int32_t az,
                           int32_t tx, int32_t ty, int32_t tz,
                           int32_t target_noise, int target_invisible);

/* Convert a retail centisecond interval to an inclusive tick interval and roll it. */
uint32_t rvn_ai_retail_freq_ticks(int32_t min_cs, int32_t max_cs, uint32_t sim_hz,
                                  struct rvn_rng *rng);

/* Return the retail sidestep direction for a blocking NPC. */
int rvn_ai_flank_strafe_dir(int32_t ax, int32_t ay, int32_t tx, int32_t ty,
                            int32_t bx, int32_t by);

/* Parse the named profile from a character definition buffer. Returns 0 on success and -1 on failure. */
int rvn_ai_profile_parse_char_def(const uint8_t *buf, size_t len,
                                 const char *char_name, struct rvn_ai_profile *out);

/* Count and hash profiles in a character definition buffer. Returns 0 on success and -1 on failure. */
int rvn_ai_count_char_def_profiles(const uint8_t *buf, size_t len,
                                   uint32_t *out_count, uint64_t *out_hash);

/* Initialize an agent at the given position and maximum health. */
void rvn_ai_agent_init(struct rvn_ai_agent *a, const struct rvn_ai_profile *p,
                       int32_t x, int32_t y, int32_t z, int32_t max_hp);

/* Return whether the agent can detect the target. */
int rvn_ai_can_detect(const struct rvn_ai_agent *a, const struct rvn_ai_target *t);

/* Advance one tick using the supplied RNG and an optional target. */
void rvn_ai_step(struct rvn_ai_agent *a, const struct rvn_ai_target *t_opt,
                 struct rvn_rng *rng, struct rvn_ai_decision *out);

/* Add the agent state to an existing hash. */
void rvn_ai_hash(const struct rvn_ai_agent *a, struct rvn_hash *h);

/* Return a deterministic digest of the agent state. */
uint64_t rvn_ai_digest(const struct rvn_ai_agent *a);

#endif /* RVN_AI_H */
