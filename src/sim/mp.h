/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SIM_MP_H
#define RVN_SIM_MP_H

#include <stddef.h>
#include <stdint.h>

#include "fmt/save.h"
#include "sim/coop.h"
#include "vfs/vfs.h"

#define RVN_MP_MAX_STARTPOS 16u
#define RVN_MP_MAX_START_PTS 8u
#define RVN_MP_MAX_NAME 48u
#define RVN_MP_MAX_DESC 512u
#define RVN_MP_MAX_ITEMS 64u
#define RVN_MP_SEATS RVN_COOP_PLAYERS
#define RVN_MP_DEV_NONE 0xFFu

#define RVN_MP_MOD_SINGLEPLAYER 0x0002u
#define RVN_MP_MOD_MULTIPLAYER  0x0004u
#define RVN_MP_MOD_DEATHMATCH   0x0008u
#define RVN_MP_MOD_MUD          0x0010u
#define RVN_MP_MOD_ZIPFILE      0x0020u
#define RVN_MP_MOD_ISDEMO       0x0040u
#define RVN_MP_MOD_SELFRUNNING  0x0080u

#define RVN_MP_SESOPT_EDITSTATS    0x0001u
#define RVN_MP_SESOPT_EDITEQUIP    0x0002u
#define RVN_MP_SESOPT_LOOTCORPSES  0x0004u
#define RVN_MP_SESOPT_NOMONSTERS   0x0008u
#define RVN_MP_SESOPT_PASSREQUIRED 0x0010u

enum rvn_mp_viewing {
  RVN_MP_VIEW_NONE = 0,
  RVN_MP_VIEW_ALL,
  RVN_MP_VIEW_SELECTABLE
};

enum rvn_mp_pking {
  RVN_MP_PK_NONE = 0,
  RVN_MP_PK_ALL,
  RVN_MP_PK_SELECTABLE
};

enum rvn_mp_access {
  RVN_MP_ACCESS_OPEN = 0,
  RVN_MP_ACCESS_NEWPLAYER,
  RVN_MP_ACCESS_GUEST,
  RVN_MP_ACCESS_VALIDATE
};

enum rvn_mp_respenalty {
  RVN_MP_RES_NONE = 0,
  RVN_MP_RES_ATPARTY,
  RVN_MP_RES_ALL
};

enum rvn_mp_respawn_kind {
  RVN_MP_SPAWN_STARTPOS = 0,
  RVN_MP_SPAWN_PARTY
};

struct rvn_mp_point {
  int32_t x, y, z;
};

struct rvn_mp_startpos {
  char name[RVN_MP_MAX_NAME];
  int32_t level;
  uint32_t point_count;
  struct rvn_mp_point points[RVN_MP_MAX_START_PTS];
};

struct rvn_mp_opts {
  char game_name[RVN_MP_MAX_NAME];
  char host_name[RVN_MP_MAX_NAME];
  uint32_t session_flags;
  enum rvn_mp_viewing viewing;
  enum rvn_mp_pking pking;
  enum rvn_mp_access access;
  enum rvn_mp_respenalty res_penalty;
  uint32_t exp_penalty_pct;
  uint32_t min_level, max_level, max_players, max_online;
  uint8_t admit_new;
  uint32_t startpos_idx;
  uint64_t join_key_hash;
};

struct rvn_mp_module {
  char dir_name[RVN_MP_MAX_NAME];
  char display_name[RVN_MP_MAX_NAME];
  char desc[RVN_MP_MAX_DESC];
  uint32_t unique_id, flags;
  struct rvn_mp_opts defaults;
  uint32_t min_hours, max_hours;
  uint32_t startpos_count;
  struct rvn_mp_startpos startpos[RVN_MP_MAX_STARTPOS];
};

struct rvn_mp_item {
  uint16_t class_id;
  uint32_t type_id;
  uint32_t amount;
};

struct rvn_mp_char {
  char name[RVN_MP_MAX_NAME];
  char archetype[RVN_MP_MAX_NAME];
  uint32_t level, exp, gold;
  int32_t strn, cons, agil, rflx, mind, luck;
  uint8_t pk_opt_in, view_opt_in, host_validated, has_equipment;
  uint32_t kills, deaths, corpse_gold;
  uint8_t corpse_present;
  int32_t corpse_x, corpse_y, corpse_z, corpse_level;
  uint64_t chr_source_hash;
  uint64_t join_key_hash;
  int32_t base_hp, base_mana, base_stamina;
  uint32_t item_count;
  struct rvn_mp_item items[RVN_MP_MAX_ITEMS];
};

struct rvn_mp_session {
  struct rvn_mp_module mod;
  struct rvn_mp_opts opts;
  struct rvn_coop_world coop;
  struct rvn_mp_char chars[RVN_MP_SEATS];
  uint8_t seat_device[RVN_MP_SEATS];
  uint8_t seat_ready[RVN_MP_SEATS];
  int32_t active_level;
  uint64_t rng_seed, tick;
};

void rvn_mp_module_init(struct rvn_mp_module *m);
int rvn_mp_module_parse_mem(const uint8_t *buf, size_t len,
                            struct rvn_mp_module *out);
int rvn_mp_module_load_vfs(const struct rvn_vfs *vfs, const char *path,
                           struct rvn_mp_module *out);
uint64_t rvn_mp_module_hash(const struct rvn_mp_module *m);
uint64_t rvn_mp_hash_join_key(const char *key);

void rvn_mp_char_defaults(struct rvn_mp_char *c, const char *name,
                          const char *archetype);
int rvn_mp_char_from_chr(struct rvn_mp_char *out, const struct rvn_chr *chr);
int rvn_mp_char_to_chr(const struct rvn_mp_char *in, const struct rvn_chr *template_opt,
                       struct rvn_chr *out);

int rvn_mp_session_init(struct rvn_mp_session *s, const struct rvn_mp_module *mod,
                        const struct rvn_mp_opts *opts_opt, uint64_t seed);
int rvn_mp_seat_assign(struct rvn_mp_session *s, uint8_t seat,
                       const struct rvn_mp_char *ch, uint8_t device_id);
int rvn_mp_seat_admit(struct rvn_mp_session *s, const struct rvn_walkmap *wm,
                      uint8_t seat, const struct rvn_mp_char *ch, uint8_t device_id);
int rvn_mp_seat_set_device(struct rvn_mp_session *s, uint8_t seat,
                           uint8_t device_id);
int rvn_mp_seat_edit_stats(struct rvn_mp_session *s, uint8_t actor_seat,
                           uint8_t target_seat, int32_t strn, int32_t cons,
                           int32_t agil, int32_t rflx, int32_t mind,
                           int32_t luck);
int rvn_mp_seat_set_equipment(struct rvn_mp_session *s, uint8_t actor_seat,
                              uint8_t target_seat, uint8_t has_equipment);
int rvn_mp_monsters_enabled(const struct rvn_mp_session *s);
int rvn_mp_can_view(const struct rvn_mp_session *s, uint8_t viewer_seat,
                    uint8_t target_seat);
int rvn_mp_can_pk(const struct rvn_mp_session *s, uint8_t attacker_seat,
                  uint8_t defender_seat);
int rvn_mp_session_begin(struct rvn_mp_session *s, const struct rvn_walkmap *wm,
                         int32_t vw, int32_t vh);
int rvn_mp_session_step(struct rvn_mp_session *s, const struct rvn_walkmap *wm,
                        const int32_t move_x[RVN_MP_SEATS],
                        const int32_t move_y[RVN_MP_SEATS], int32_t speed);
int rvn_mp_attack_seat(struct rvn_mp_session *s, uint8_t attacker_seat,
                       uint8_t defender_seat, int32_t dmg);
int rvn_mp_loot_corpse(struct rvn_mp_session *s, uint8_t looter_seat,
                       uint8_t dead_seat);
int rvn_mp_respawn_seat(struct rvn_mp_session *s, const struct rvn_walkmap *wm,
                        uint8_t seat, enum rvn_mp_respawn_kind kind);

int rvn_mp_char_save_file(const struct rvn_mp_char *c, const char *path);
int rvn_mp_char_load_file(const char *path, struct rvn_mp_char *out);
int rvn_mp_session_save_dir(const struct rvn_mp_session *s, const char *dir);
int rvn_mp_session_load_dir(const char *dir, struct rvn_mp_session *out);
uint64_t rvn_mp_session_digest(const struct rvn_mp_session *s);

#endif /* RVN_SIM_MP_H */
