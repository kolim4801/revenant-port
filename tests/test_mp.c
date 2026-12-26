#define _POSIX_C_SOURCE 200809L
#include "sim/mp.h"
#include "sim/walkmap.h"
#include "sim/world.h"
#include "sim/catalog.h"
#include "vfs/vfs.h"
#include "core/core.h"
#include "fmt/save.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef RVN_TEST_TMP_DIR
#define RVN_TEST_TMP_DIR "."
#endif

#define CHECK(cond) do { if (!(cond)) { \
  fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); exit(EXIT_FAILURE); \
} } while (0)

static void make_tmp_dir(char *dir, size_t cap, const char *tag)
{
  if (mkdir(RVN_TEST_TMP_DIR, 0777) != 0 && errno != EEXIST) CHECK(0);
  int n = snprintf(dir, cap, "%s/%s-%ld", RVN_TEST_TMP_DIR, tag, (long)getpid());
  CHECK(n > 0 && (size_t)n < cap);
  CHECK(mkdir(dir, 0700) == 0);
}

static char *join_path(const char *dir, const char *name);

static void remove_session_dir(const char *dir)
{
  DIR *stream = opendir(dir);
  CHECK(stream != NULL);
  for (;;) {
    errno = 0;
    const struct dirent *entry = readdir(stream);
    if (entry == NULL) {
      CHECK(errno == 0);
      break;
    }
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
    char *path = join_path(dir, entry->d_name);
    struct stat st;
    CHECK(lstat(path, &st) == 0);
    if (S_ISREG(st.st_mode)) CHECK(unlink(path) == 0);
    free(path);
  }
  CHECK(closedir(stream) == 0);
  CHECK(rmdir(dir) == 0);
}

static void make_flat_walkmap(struct rvn_walkmap *wm)
{
  uint8_t cells[64 * 64];
  memset(cells, 1, sizeof cells);
  rvn_walkmap_init(wm);
  CHECK(rvn_walkmap_stamp_grid(wm, -512, -512, -1, 0, 0, 0, cells, 64, 64) == RVN_WALK_OK);
}

static struct rvn_mp_module test_module;

static void test_module_and_rules(const struct rvn_walkmap *wm)
{
  static const uint8_t def[] =
    "MODULE \"Arena\" BEGIN NAME \"Test Arena\" VERSION 1.0 UNIQUEID 0x12345678 "
    "FLAGS GAMEMOD_MULTIPLAYER | GAMEMOD_DEATHMATCH "
    "SESSIONFLAGS SESOPT_FLAGS_EDITSTATS | SESOPT_FLAGS_LOOTCORPSES "
    "VIEWING SESOPT_VIEWING_SELECTABLE PKING SESOPT_PKING_SELECTABLE "
    "ACCESS SESOPT_ACCESS_OPEN RESPENALTY SESOPT_RESPENALTY_ATPARTY "
    "PENALTY 25 MINLEVEL 1 MAXLEVEL 10 MAXPLAYERS 4 DESC \"Line1 \" \\ \r\n"
    " \"Line2\" STARTPOS \"S0\" LEVEL 0 POINTS (0,0,0)(32,0,0) END";
  struct rvn_mp_module m, before;
  CHECK(rvn_mp_module_parse_mem(def, sizeof def - 1, &m) == 0);
  const struct rvn_mp_opts *o = &m.defaults;
  CHECK(strcmp(m.dir_name, "Arena") == 0 && strcmp(m.display_name, "Test Arena") == 0);
  CHECK(m.unique_id == 0x12345678u && m.flags == (RVN_MP_MOD_MULTIPLAYER | RVN_MP_MOD_DEATHMATCH));
  CHECK(o->session_flags == (RVN_MP_SESOPT_EDITSTATS | RVN_MP_SESOPT_LOOTCORPSES));
  CHECK(o->viewing == RVN_MP_VIEW_SELECTABLE && o->pking == RVN_MP_PK_SELECTABLE);
  CHECK(o->access == RVN_MP_ACCESS_OPEN && o->res_penalty == RVN_MP_RES_ATPARTY);
  CHECK(o->exp_penalty_pct == 25 && o->min_level == 1 && o->max_level == 10 && o->max_players == 4);
  CHECK(strcmp(m.desc, "Line1 Line2") == 0 && m.startpos_count == 1);
  const struct rvn_mp_startpos *p = &m.startpos[0];
  CHECK(strcmp(p->name, "S0") == 0 && p->level == 0 && p->point_count == 2);
  CHECK(p->points[0].x == 0 && p->points[0].y == 0 && p->points[0].z == 0);
  CHECK(p->points[1].x == 32 && p->points[1].y == 0 && p->points[1].z == 0);
  memcpy(&before, &m, sizeof m);
  CHECK(rvn_mp_module_parse_mem(def, sizeof def - sizeof "END", &m) == -1);
  CHECK(memcmp(&before, &m, sizeof m) == 0);

  test_module = m;
  struct rvn_mp_session s;
  static const uint8_t closed_def[] = "MODULE \"Closed\" BEGIN ADMITNEW 0 END";
  CHECK(rvn_mp_module_parse_mem(closed_def, sizeof closed_def - 1, &before) == 0);
  CHECK(before.defaults.admit_new == 0);
  CHECK(rvn_mp_session_init(&s, &before, NULL, 1) == 0);
  CHECK(s.opts.admit_new == 0);
  static const uint8_t bad0_def[] = "MODULE \"Bad0\" BEGIN MAXPLAYERS 0 END";
  static const uint8_t bad257_def[] = "MODULE \"Bad257\" BEGIN MAXPLAYERS 257 END";
  static const uint8_t ok32_def[] = "MODULE \"Ok32\" BEGIN MAXPLAYERS 32 END";
  CHECK(rvn_mp_module_parse_mem(bad0_def, sizeof bad0_def - 1, &before) == -1);
  CHECK(rvn_mp_module_parse_mem(bad257_def, sizeof bad257_def - 1, &before) == -1);
  CHECK(rvn_mp_module_parse_mem(ok32_def, sizeof ok32_def - 1, &before) == 0 &&
        before.defaults.max_players == 32u);
  struct rvn_mp_module bad_mod = m;
  bad_mod.startpos_count = RVN_MP_MAX_STARTPOS + 1u;
  CHECK(rvn_mp_session_init(&s, &bad_mod, NULL, 1) == -1);
  bad_mod = m;
  bad_mod.startpos[0].point_count = RVN_MP_MAX_START_PTS + 1u;
  CHECK(rvn_mp_session_init(&s, &bad_mod, NULL, 1) == -1);
  struct rvn_mp_char ch;
  rvn_mp_char_defaults(&ch, "Hero", "Warrior");
  CHECK(ch.host_validated == 0);
  ch.exp = 1000; ch.gold = 400; ch.pk_opt_in = 1;
  CHECK(rvn_mp_session_init(&s, &m, NULL, 1) == 0);
  s.opts.min_level = 2; CHECK(rvn_mp_seat_assign(&s, 0, &ch, 0) != 0); s.opts.min_level = 1;
  ch.level = 11; CHECK(rvn_mp_seat_assign(&s, 0, &ch, 0) != 0);
  ch.level = 1; s.opts.access = RVN_MP_ACCESS_NEWPLAYER;
  ch.level = 2; CHECK(rvn_mp_seat_assign(&s, 0, &ch, 0) != 0);
  ch.level = 1; ch.has_equipment = 1; CHECK(rvn_mp_seat_assign(&s, 0, &ch, 0) != 0);
  ch.has_equipment = 0; s.opts.access = RVN_MP_ACCESS_GUEST;
  ch.level = 2; CHECK(rvn_mp_seat_assign(&s, 0, &ch, 0) != 0);
  ch.level = 1;
  s.opts.access = RVN_MP_ACCESS_VALIDATE;
  CHECK(rvn_mp_seat_assign(&s, 0, &ch, 0) != 0);
  ch.host_validated = 1; CHECK(rvn_mp_seat_assign(&s, 0, &ch, 0) == 0);
  s.opts.max_players = 1; CHECK(rvn_mp_seat_assign(&s, 1, &ch, 1) != 0); s.opts.max_players = 4;
  CHECK(rvn_mp_seat_assign(&s, 1, &ch, 0) != 0);
  s.opts.max_online = 1; CHECK(rvn_mp_seat_assign(&s, 1, &ch, 1) != 0); s.opts.max_online = 0;
  const uint32_t session_flags = s.opts.session_flags;
  s.opts.session_flags |= RVN_MP_SESOPT_PASSREQUIRED;
  s.opts.join_key_hash = 0;
  CHECK(rvn_mp_seat_assign(&s, 1, &ch, 1) != 0);
  s.opts.join_key_hash = rvn_mp_hash_join_key("arena-key");
  ch.join_key_hash = rvn_mp_hash_join_key("wrong");
  CHECK(rvn_mp_seat_assign(&s, 1, &ch, 1) != 0);
  ch.join_key_hash = s.opts.join_key_hash;
  CHECK(rvn_mp_seat_assign(&s, 1, &ch, 1) == 0);
  s.opts.session_flags = session_flags;
  s.opts.join_key_hash = 0;
  ch.join_key_hash = 0;
  s.chars[1].join_key_hash = 0;

  s.opts.session_flags &= ~RVN_MP_SESOPT_EDITEQUIP;
  CHECK(rvn_mp_seat_set_equipment(&s, 0, 1, 1) != 0 && !s.chars[1].has_equipment);
  s.opts.session_flags |= RVN_MP_SESOPT_EDITEQUIP;
  CHECK(rvn_mp_seat_set_equipment(&s, 1, 1, 1) != 0 && !s.chars[1].has_equipment);
  CHECK(rvn_mp_seat_set_equipment(&s, 0, 1, 1) == 0 && s.chars[1].has_equipment);
  CHECK(rvn_mp_seat_set_equipment(&s, 0, 1, 0) == 0);
  CHECK(rvn_mp_monsters_enabled(&s) == 1);
  s.opts.session_flags |= RVN_MP_SESOPT_NOMONSTERS;
  CHECK(rvn_mp_monsters_enabled(&s) == 0);
  s.opts.session_flags = session_flags;

  CHECK(rvn_mp_seat_assign(&s, 2, &ch, 2) == 0);
  CHECK(rvn_mp_seat_set_device(&s, 0, 4) == 0 && s.seat_device[0] == 4);
  CHECK(rvn_mp_seat_set_device(&s, 0, 1) != 0 && s.seat_device[0] == 4);
  CHECK(rvn_mp_seat_edit_stats(&s, 0, 0, 10, 10, 10, 10, 10, 10) == 0);
  CHECK(rvn_mp_seat_edit_stats(&s, 1, 1, 10, 10, 10, 10, 10, 10) != 0);
  s.opts.viewing = RVN_MP_VIEW_NONE; CHECK(rvn_mp_can_view(&s, 0, 0) && !rvn_mp_can_view(&s, 0, 1));
  s.opts.viewing = RVN_MP_VIEW_ALL; CHECK(rvn_mp_can_view(&s, 0, 1));
  s.opts.viewing = RVN_MP_VIEW_SELECTABLE; s.chars[1].view_opt_in = 0; CHECK(!rvn_mp_can_view(&s, 0, 1));
  s.chars[0].view_opt_in = s.chars[1].view_opt_in = 1; CHECK(rvn_mp_can_view(&s, 0, 1));
  s.opts.pking = RVN_MP_PK_NONE; CHECK(!rvn_mp_can_pk(&s, 1, 0));
  s.chars[0].pk_opt_in = 0; s.opts.pking = RVN_MP_PK_ALL; CHECK(rvn_mp_can_pk(&s, 1, 0));
  s.opts.pking = RVN_MP_PK_SELECTABLE; CHECK(!rvn_mp_can_pk(&s, 1, 0));
  s.chars[0].pk_opt_in = 1; CHECK(rvn_mp_can_pk(&s, 1, 0));

  CHECK(rvn_mp_session_begin(&s, wm, 640, 480) == 0 && s.coop.owner == 0);
  CHECK(s.coop.on == 1);
  CHECK(rvn_mp_seat_assign(&s, 3, &ch, 3) != 0);
  s.opts.admit_new = 0;
  CHECK(rvn_mp_seat_admit(&s, wm, 3, &ch, 3) != 0);
  CHECK(!s.seat_ready[3] && !s.coop.seats[3].active);
  s.opts.admit_new = 1;
  s.opts.max_online = 3; CHECK(rvn_mp_seat_admit(&s, wm, 3, &ch, 3) != 0); s.opts.max_online = 0;
  CHECK(rvn_mp_seat_admit(&s, wm, 3, &ch, 3) == 0);
  CHECK(s.seat_ready[3] && s.coop.seats[3].active && s.coop.seats[3].alive);
  CHECK(s.coop.seats[3].hp == s.coop.seats[0].hp &&
        s.coop.seats[3].max_hp == s.coop.seats[0].max_hp);
  CHECK(s.coop.seats[3].mana == 25 && s.coop.seats[3].max_mana == 25);
  CHECK(s.coop.seats[3].stamina == 75 && s.coop.seats[3].max_stamina == 75);
  CHECK(rvn_coop_world_in_view(&s.coop, s.coop.cam_x, s.coop.cam_y,
                              s.coop.seats[3].nav.walker.x, s.coop.seats[3].nav.walker.y,
                              s.coop.seats[3].nav.walker.z) == 1);
  const int32_t saved_ax = s.coop.seats[1].nav.walker.x;
  const int32_t saved_al = s.coop.seats[1].nav.level;
  const int32_t saved_hp = s.coop.seats[0].hp;
  s.coop.seats[1].nav.walker.x = s.coop.seats[0].nav.walker.x + RVN_NAV_DEFAULT_TARGET_DIST + 16;
  CHECK(rvn_mp_attack_seat(&s, 1, 0, 999) == -1 && s.coop.seats[0].hp == saved_hp);
  s.coop.seats[1].nav.walker.x = saved_ax;
  s.coop.seats[1].nav.level = s.coop.seats[0].nav.level + 1;
  CHECK(rvn_mp_attack_seat(&s, 1, 0, 999) == -1 && s.coop.seats[0].hp == saved_hp);
  s.coop.seats[1].nav.level = saved_al;
  CHECK(rvn_mp_attack_seat(&s, 1, 0, 999) == 0 && s.coop.owner != 0);
  CHECK(s.chars[0].corpse_present == 1 && s.chars[0].corpse_gold == 100);
  s.opts.session_flags &= ~RVN_MP_SESOPT_LOOTCORPSES; CHECK(rvn_mp_loot_corpse(&s, 1, 0) != 0);
  s.opts.session_flags |= RVN_MP_SESOPT_LOOTCORPSES;
  const int32_t loot_x = s.coop.seats[1].nav.walker.x;
  const int32_t loot_level = s.coop.seats[1].nav.level;
  s.coop.seats[1].nav.walker.x = s.chars[0].corpse_x + RVN_NAV_DEFAULT_INTERACT_DIST + 16;
  CHECK(rvn_mp_loot_corpse(&s, 1, 0) == -1);
  s.coop.seats[1].nav.walker.x = loot_x;
  s.coop.seats[1].nav.level = s.chars[0].corpse_level + 1;
  CHECK(rvn_mp_loot_corpse(&s, 1, 0) == -1);
  s.coop.seats[1].nav.level = loot_level;
  s.chars[1].gold = UINT32_MAX - 10u;
  CHECK(rvn_mp_loot_corpse(&s, 1, 0) == -1);
  CHECK(s.chars[1].gold == UINT32_MAX - 10u && s.chars[0].corpse_present == 1 && s.chars[0].corpse_gold == 100);
  s.chars[1].gold = 400u;
  CHECK(rvn_mp_loot_corpse(&s, 1, 0) == 0 && s.chars[1].gold == 500);
  CHECK(rvn_mp_respawn_seat(&s, wm, 0, RVN_MP_SPAWN_PARTY) == 0);
  CHECK(s.chars[0].exp == 750 &&
        rvn_coop_world_in_view(&s.coop, s.coop.cam_x, s.coop.cam_y,
                              s.coop.seats[0].nav.walker.x, s.coop.seats[0].nav.walker.y,
                              s.coop.seats[0].nav.walker.z) == 1);
  CHECK(rvn_mp_attack_seat(&s, 1, 2, 999) == 0 && s.chars[2].corpse_present == 1);
  s.mod.startpos[0].level = s.active_level + 1;
  CHECK(rvn_mp_respawn_seat(&s, wm, 2, RVN_MP_SPAWN_STARTPOS) == -1);
  CHECK(s.coop.seats[2].alive == 0 && s.chars[2].exp == 1000);
  s.mod.startpos[0].level = s.active_level;
  s.mod.startpos[0].points[0] = (struct rvn_mp_point){9999, 9999, 0};
  CHECK(rvn_mp_respawn_seat(&s, wm, 2, RVN_MP_SPAWN_STARTPOS) == 0 && s.chars[2].exp == 1000);
  CHECK(s.coop.seats[2].alive == 1 && s.chars[2].corpse_present == 1);
  CHECK(rvn_mp_loot_corpse(&s, 1, 2) == 0 && s.chars[2].corpse_present == 0 && s.chars[1].gold == 600);
  CHECK(s.coop.owner == 1 && rvn_mp_seat_set_device(&s, 1, RVN_MP_DEV_NONE) == 0);
  CHECK(s.seat_device[1] == RVN_MP_DEV_NONE && s.coop.owner < 4 && s.coop.owner != 1);
  CHECK(!rvn_mp_can_pk(&s, 1, 0) && rvn_mp_attack_seat(&s, 1, 0, 10) == -1);
  CHECK(rvn_mp_attack_seat(&s, 0, 2, 999) == 0);
  CHECK(rvn_mp_loot_corpse(&s, 1, 2) == -1);
  s.opts.max_online = 3;
  CHECK(rvn_mp_seat_set_device(&s, 1, 5) == -1);
  s.opts.max_online = 4;
  CHECK(rvn_mp_seat_set_device(&s, 1, 5) == 0 && s.seat_device[1] == 5);
  CHECK(rvn_mp_can_pk(&s, 1, 0) == 1 && rvn_mp_loot_corpse(&s, 1, 2) == 0);

  struct rvn_mp_session admit_s;
  CHECK(rvn_mp_session_init(&admit_s, &test_module, NULL, 1) == 0);
  CHECK(rvn_mp_seat_assign(&admit_s, 0, &ch, 0) == 0);
  CHECK(rvn_mp_session_begin(&admit_s, wm, 640, 480) == 0);
  admit_s.coop.seats[0].alive = 0;
  admit_s.mod.startpos[0].level = admit_s.active_level + 1;
  CHECK(rvn_mp_seat_admit(&admit_s, wm, 1, &ch, 1) == -1 && !admit_s.seat_ready[1]);
  admit_s.mod.startpos[0].level = admit_s.active_level;
  struct rvn_mp_char custom = ch;
  custom.base_mana = 90;
  custom.base_stamina = 110;
  CHECK(rvn_mp_seat_admit(&admit_s, wm, 1, &custom, 1) == 0 && admit_s.seat_ready[1]);
  CHECK(admit_s.coop.seats[1].mana == 90 && admit_s.coop.seats[1].max_mana == 90 &&
        admit_s.coop.seats[1].stamina == 110 && admit_s.coop.seats[1].max_stamina == 110);
}

static void test_persistence_and_trace(const struct rvn_walkmap *wm)
{
  struct rvn_mp_session s, s2 = {0}, a, b;
  struct rvn_mp_session *sessions[] = {&s, &a, &b};
  const char *names[] = {"P0", "P1", "P2", "P3"};
  struct rvn_mp_char chars[4];
  for (uint8_t i = 0; i < 4; ++i) rvn_mp_char_defaults(&chars[i], names[i], "Warrior");
  for (size_t j = 0; j < sizeof sessions / sizeof sessions[0]; ++j) {
    CHECK(rvn_mp_session_init(sessions[j], &test_module, NULL, 1) == 0);
    for (uint8_t i = 0; i < 4; ++i) {
      CHECK(rvn_mp_seat_assign(sessions[j], i, &chars[i], i) == 0);
    }
    CHECK(rvn_mp_session_begin(sessions[j], wm, 640, 480) == 0);
    sessions[j]->opts.pking = RVN_MP_PK_ALL;
  }

  int32_t move_x[RVN_MP_SEATS] = {0}, move_y[RVN_MP_SEATS] = {0};
  for (int tick = 0; tick < 10; ++tick)
    CHECK(rvn_mp_session_step(&s, wm, move_x, move_y, 2) == 0);
  char dir[sizeof RVN_TEST_TMP_DIR + 40], path[sizeof dir + 32];
  make_tmp_dir(dir, sizeof dir, "mp-test");
  CHECK(rvn_mp_session_save_dir(&s, dir) == 0);
  int n = snprintf(path, sizeof path, "%s/seat_1_0.rvnc", dir);
  CHECK(n > 0 && (size_t)n < sizeof path);
  CHECK(access(path, F_OK) == 0);
  CHECK(rvn_mp_session_load_dir(dir, &s2) == 0);
  CHECK(rvn_mp_session_digest(&s2) == rvn_mp_session_digest(&s));

  CHECK(rvn_mp_session_step(&s, wm, move_x, move_y, 2) == 0);
  CHECK(rvn_mp_session_save_dir(&s, dir) == 0);
  CHECK(access(path, F_OK) != 0 && errno == ENOENT);
  n = snprintf(path, sizeof path, "%s/seat_2_0.rvnc", dir);
  CHECK(n > 0 && (size_t)n < sizeof path);
  CHECK(access(path, F_OK) == 0);
  CHECK(rvn_mp_session_load_dir(dir, &s2) == 0);
  CHECK(rvn_mp_session_digest(&s2) == rvn_mp_session_digest(&s));
  CHECK(rvn_mp_seat_set_device(&s2, 1, 4) == 0 && s2.seat_device[1] == 4);
  const uint64_t digest = rvn_mp_session_digest(&s2);
  unsigned char saved[sizeof s2];
  memcpy(saved, &s2, sizeof saved);
  FILE *file = fopen(path, "r+b");
  CHECK(file != NULL);
  int byte = fgetc(file);
  CHECK(byte != EOF && fseek(file, 0, SEEK_SET) == 0);
  CHECK(fputc((int)((unsigned)byte ^ 0xFFu), file) != EOF);
  CHECK(fclose(file) == 0);
  CHECK(rvn_mp_session_load_dir(dir, &s2) == -1);
  CHECK(rvn_mp_session_digest(&s2) == digest && memcmp(saved, &s2, sizeof saved) == 0);
  remove_session_dir(dir);

  /* L5-10a: 30 minutes at 30 Hz. */
  for (uint32_t t = 0; t < 54000u; ++t) {
    const int32_t axis = (t / 30u) % 2u ? -RVN_NAV_AXIS_MAX / 4 : RVN_NAV_AXIS_MAX / 4;
    for (unsigned i = 0; i < RVN_MP_SEATS; ++i) {
      move_x[i] = (t / 60u) % 2u ? 0 : axis;
      move_y[i] = (t / 60u) % 2u ? axis : 0;
    }
    for (size_t j = 1; j < sizeof sessions / sizeof sessions[0]; ++j) {
      struct rvn_mp_session *run = sessions[j];
      if (t % 1800u == 0u) {
        CHECK(rvn_mp_attack_seat(run, 0, 3, 999) == 0);
        CHECK(rvn_mp_respawn_seat(run, wm, 3, RVN_MP_SPAWN_STARTPOS) == 0);
      }
      CHECK(rvn_mp_session_step(run, wm, move_x, move_y, 2) == 0 && run->coop.split == 0);
    }
  }
  CHECK(rvn_mp_session_digest(&a) == rvn_mp_session_digest(&b));
}

static char *join_path(const char *dir, const char *name)
{
  size_t dir_len = strlen(dir), name_len = strlen(name);
  CHECK(dir_len < SIZE_MAX - name_len - 1);
  char *path = malloc(dir_len + name_len + 2);
  CHECK(path != NULL);
  memcpy(path, dir, dir_len);
  path[dir_len] = '/';
  memcpy(path + dir_len + 1, name, name_len + 1);
  return path;
}

static int has_suffix(const char *name, const char *suffix)
{
  size_t len = strlen(name), suffix_len = strlen(suffix);
  if (len < suffix_len) return 0;
  name += len - suffix_len;
  while (*suffix) {
    char ch = *name++;
    if (ch >= 'A' && ch <= 'Z') ch = (char)(ch + ('a' - 'A'));
    if (ch != *suffix++) return 0;
  }
  return 1;
}

static int compare_paths(const void *a, const void *b)
{
  return strcmp(*(char *const *)a, *(char *const *)b);
}

static char **list_modules(const char *root, size_t *count)
{
  char *modules_dir = join_path(root, "Modules");
  DIR *dir = opendir(modules_dir);
  CHECK(dir != NULL);

  char **paths = NULL;
  *count = 0;
  for (;;) {
    errno = 0;
    const struct dirent *entry = readdir(dir);
    if (entry == NULL) {
      CHECK(errno == 0);
      break;
    }
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0 ||
        !has_suffix(entry->d_name, ".rvm")) continue;

    char *path = join_path(modules_dir, entry->d_name);
    struct stat st;
    CHECK(stat(path, &st) == 0);
    if (!S_ISREG(st.st_mode)) {
      free(path);
      continue;
    }
    CHECK(*count < SIZE_MAX / sizeof *paths);
    char **grown = realloc(paths, (*count + 1) * sizeof *paths);
    CHECK(grown != NULL);
    paths = grown;
    paths[(*count)++] = path;
  }
  CHECK(closedir(dir) == 0);
  free(modules_dir);
  CHECK(*count >= 7);
  qsort(paths, *count, sizeof *paths, compare_paths);
  return paths;
}

static int compare_entries(const void *a, const void *b)
{
  const struct rvn_vfs_entry_info *lhs = a, *rhs = b;
  return strcmp(lhs->path, rhs->path);
}

static void check_chr_export(const struct rvn_mp_char *mc, const struct rvn_chr *orig)
{
  struct rvn_chr exported = {0}, parsed = {0};
  struct rvn_mp_char result;
  uint8_t *bytes = NULL;
  size_t len = 0;
  CHECK(rvn_mp_char_to_chr(mc, orig, &exported) == 0);
  CHECK(rvn_chr_write(&exported, &bytes, &len) == RVN_SAVE_OK);
  CHECK(rvn_chr_parse(bytes, len, &parsed) == RVN_SAVE_OK);
  CHECK(rvn_mp_char_from_chr(&result, &parsed) == 0);
  CHECK(strcmp(result.name, mc->name) == 0 && strcmp(result.archetype, mc->archetype) == 0);
  CHECK(result.level == mc->level && result.exp == mc->exp);
  CHECK(result.base_hp == mc->base_hp && result.base_mana == mc->base_mana &&
        result.base_stamina == mc->base_stamina);
  CHECK(result.strn == mc->strn && result.cons == mc->cons && result.agil == mc->agil &&
        result.rflx == mc->rflx && result.mind == mc->mind && result.luck == mc->luck);
  CHECK(result.gold == mc->gold);
  free(bytes); rvn_chr_free(&exported); rvn_chr_free(&parsed);
}

static void test_chr_export(void)
{
  struct rvn_mp_char mc;
  rvn_mp_char_defaults(&mc, "Synthetic", "Bayne");
  mc.level = 7; mc.exp = 1234; mc.base_hp = 180; mc.base_mana = 70; mc.base_stamina = 90;
  mc.strn = 11; mc.cons = 12; mc.agil = 13; mc.rflx = 14; mc.mind = 15; mc.luck = 16;
  mc.gold = 777;
  check_chr_export(&mc, NULL);
  struct rvn_chr money_template = {0};
  CHECK(rvn_mp_char_to_chr(&mc, NULL, &money_template) == 0);
  mc.gold = 0;
  check_chr_export(&mc, NULL);
  check_chr_export(&mc, &money_template);
  rvn_chr_free(&money_template);
}

static int load_owner_chars(const struct rvn_vfs *vfs, struct rvn_mp_char chars[RVN_MP_SEATS])
{
  struct rvn_vfs_entry_info *entries;
  size_t count, chr_count = 0;
  CHECK(rvn_vfs_list(vfs, "", &entries, &count) == RVN_VFS_OK);
  for (size_t i = 0; i < count; ++i) {
    if (has_suffix(entries[i].path, ".chr")) entries[chr_count++] = entries[i];
  }
  if (chr_count < RVN_MP_SEATS) {
    free(entries);
    return 0;
  }

  qsort(entries, chr_count, sizeof *entries, compare_entries);
  for (size_t i = 0; i < RVN_MP_SEATS; ++i) {
    uint8_t *buf;
    size_t len;
    struct rvn_chr chr;
    CHECK(rvn_vfs_read(vfs, entries[i].path, RVN_SAVE_MAX_BYTES, &buf, &len) == RVN_VFS_OK);
    rvn_chr_init(&chr);
    CHECK(rvn_chr_parse(buf, len, &chr) == RVN_SAVE_OK);
    free(buf);
    CHECK(rvn_mp_char_from_chr(&chars[i], &chr) == 0);
    if (i == 0) {
      struct rvn_mp_char changed = chars[i];
      strcpy(changed.name, "Exported Hero");
      changed.level = 7; changed.exp = 4500; changed.gold = 123;
      changed.base_hp = 180; changed.base_mana = 80; changed.base_stamina = 90;
      changed.strn = 11; changed.cons = 12; changed.agil = 13;
      changed.rflx = 14; changed.mind = 15; changed.luck = 16;
      check_chr_export(&changed, &chr);
    }
    rvn_chr_free(&chr);
    chars[i].gold = 400;
    chars[i].pk_opt_in = 1;
  }
  free(entries);
  return 1;
}

static void owner_gate(const char *root)
{
  const uint32_t dm_flags = RVN_MP_MOD_MULTIPLAYER | RVN_MP_MOD_DEATHMATCH;
  struct rvn_mp_module dm_mod = {0};
  struct rvn_mp_char chars[RVN_MP_SEATS] = {0};
  struct rvn_vfs dm_vfs, img_vfs;
  size_t count, singleplayer = 0, deathmatch = 0;
  int found = 0;

  rvn_vfs_init(&dm_vfs);
  char **paths = list_modules(root, &count);
  for (size_t i = 0; i < count; ++i) {
    struct rvn_vfs vfs;
    struct rvn_mp_module mod;
    rvn_vfs_init(&vfs);
    CHECK(rvn_vfs_mount_zip(&vfs, paths[i]) == RVN_VFS_OK);
    free(paths[i]);
    CHECK(rvn_mp_module_load_vfs(&vfs, "module.def", &mod) == 0);
    if (mod.flags & RVN_MP_MOD_SINGLEPLAYER) ++singleplayer;
    if ((mod.flags & dm_flags) == dm_flags) {
      ++deathmatch;
      CHECK(mod.startpos_count >= 4);
      if (!found && load_owner_chars(&vfs, chars)) {
        dm_mod = mod;
        dm_vfs = vfs;
        found = 1;
        for (size_t j = 0; j < RVN_MP_SEATS; ++j) {
          CHECK(chars[j].level >= dm_mod.defaults.min_level &&
                (!dm_mod.defaults.max_level || chars[j].level <= dm_mod.defaults.max_level));
          CHECK(chars[j].base_hp > 0 && chars[j].item_count > 0 &&
                chars[j].has_equipment == 1 && strcmp(chars[j].archetype, "Player") != 0);
        }
        continue;
      }
    }
    rvn_vfs_destroy(&vfs);
  }
  free(paths);
  CHECK(singleplayer >= 1 && deathmatch >= 6 && found);

  char *imagery = join_path(root, "imagery.rvi");
  rvn_vfs_init(&img_vfs);
  CHECK(rvn_vfs_mount_zip(&img_vfs, imagery) == RVN_VFS_OK);
  free(imagery);

  struct rvn_world world;
  struct rvn_catalog cat;
  struct rvn_walkmap wm;
  rvn_world_init(&world);
  rvn_catalog_init(&cat);
  rvn_walkmap_init(&wm);
  CHECK(rvn_world_load_vfs(&dm_vfs, dm_mod.startpos[0].level, &world) == RVN_WORLD_OK);
  CHECK(rvn_catalog_load_vfs(&img_vfs, &dm_vfs, &cat) == RVN_CATALOG_OK);
  CHECK(rvn_walkmap_build_vfs(&world, &cat, &img_vfs, &wm) == RVN_WALK_OK);

  struct rvn_mp_session s1, s2, s_rt = {0};
  struct rvn_mp_session *sessions[] = {&s1, &s2};
  for (size_t j = 0; j < sizeof sessions / sizeof sessions[0]; ++j) {
    struct rvn_mp_session *run = sessions[j];
    CHECK(rvn_mp_session_init(run, &dm_mod, NULL, 1u) == 0);
    for (uint8_t i = 0; i < RVN_MP_SEATS; ++i)
      CHECK(rvn_mp_seat_assign(run, i, &chars[i], i) == 0);
    run->opts.startpos_idx = 0;
    CHECK(rvn_mp_session_begin(run, &wm, 640, 480) == 0);
    run->opts.pking = RVN_MP_PK_ALL;
    run->opts.session_flags |= RVN_MP_SESOPT_LOOTCORPSES;

    int32_t move_x[RVN_MP_SEATS] = {0}, move_y[RVN_MP_SEATS] = {0};
    for (uint32_t t = 0; t < 120u; ++t) {
      const int32_t axis = (t / 30u) % 2u ? -RVN_NAV_AXIS_MAX / 4 : RVN_NAV_AXIS_MAX / 4;
      for (unsigned i = 0; i < RVN_MP_SEATS; ++i) {
        const int32_t seat_axis = i % 2u ? -axis : axis;
        move_x[i] = (t / 60u) % 2u ? 0 : seat_axis;
        move_y[i] = (t / 60u) % 2u ? seat_axis : 0;
      }
      CHECK(rvn_mp_session_step(run, &wm, move_x, move_y, 2) == 0 && run->coop.split == 0);
    }
    CHECK(rvn_mp_attack_seat(run, 1, 0, 999) == 0);
    CHECK(rvn_mp_loot_corpse(run, 1, 0) == 0 && run->chars[1].gold == 500);
    CHECK(rvn_mp_respawn_seat(run, &wm, 0, RVN_MP_SPAWN_PARTY) == 0);
    const struct rvn_walker *respawned = &run->coop.seats[0].nav.walker;
    CHECK(rvn_coop_world_in_view(&run->coop, run->coop.cam_x, run->coop.cam_y,
                                 respawned->x, respawned->y, respawned->z) == 1);
  }
  const uint64_t digest = rvn_mp_session_digest(&s1);
  CHECK(digest == rvn_mp_session_digest(&s2));

  char dir[sizeof RVN_TEST_TMP_DIR + 40];
  make_tmp_dir(dir, sizeof dir, "mp-owner");
  CHECK(rvn_mp_session_save_dir(&s1, dir) == 0);
  CHECK(rvn_mp_session_load_dir(dir, &s_rt) == 0);
  CHECK(digest == rvn_mp_session_digest(&s_rt));
  remove_session_dir(dir);

  rvn_walkmap_free(&wm);
  rvn_catalog_free(&cat);
  rvn_world_free(&world);
  rvn_vfs_destroy(&img_vfs);
  rvn_vfs_destroy(&dm_vfs);
}

static void test_chr_import(const struct rvn_walkmap *wm)
{
  uint8_t tail[37 + 11 * 8 + 62 + 70] = {0};
  struct rvn_chr chr = {
    .hdr_u16 = {0, 0, 0x82u, 0}, .name_len = 8, .name = "MorgTest",
    .tail = tail, .tail_len = sizeof tail
  };
  static const struct {
    uint32_t value;
    char tag[4];
  } stats[] = {
    {5, "LEV"}, {300, "EXP"}, {220, "HLT"}, {170, "MAN"}, {103, "FAT"},
    {20, "STRN"}, {19, "CONS"}, {18, "AGIL"}, {17, "RFLX"},
    {16, "MIND"}, {15, "LUCK"}
  };
  tail[36] = 11;
  for (size_t j = 0; j < sizeof stats / sizeof stats[0]; ++j) {
    uint8_t *entry = tail + 37 + j * 8;
    for (unsigned i = 0; i < 4; ++i) {
      entry[i] = (uint8_t)(stats[j].value >> (8u * i));
      entry[4 + i] = (uint8_t)(stats[j].tag[i] ^ 0x80u);
    }
  }

  const size_t pos1 = 37 + 11 * 8;
  const size_t pos2 = pos1 + 62;
  static const uint8_t item_flags[] = {0xc0, 0x04, 0x40, 0x00};
  tail[pos1] = 1;
  tail[pos1 + 2] = 0x07;
  tail[pos1 + 4] = 0x38;
  memcpy(tail + pos1 + 12, item_flags, sizeof item_flags);
  tail[pos1 + 61] = 0;
  tail[pos2] = 8;
  memcpy(tail + pos2 + 12, item_flags, sizeof item_flags);
  tail[pos2 + 61] = 1;
  tail[pos2 + 62] = 250;
  for (size_t i = 0; i < 4; ++i)
    tail[pos2 + 66 + i] = (uint8_t)("AMT"[i] ^ 0x80u);

  struct rvn_mp_char imp, imp_rt;
  CHECK(rvn_mp_char_from_chr(&imp, &chr) == 0);
  CHECK(imp.host_validated == 0);
  CHECK(strcmp(imp.name, "MorgTest") == 0);
  CHECK(strcmp(imp.archetype, "Morganna") == 0);
  CHECK(imp.level == 5 && imp.exp == 300 && imp.gold == 250);
  CHECK(imp.base_hp == 220 && imp.base_mana == 170 && imp.base_stamina == 103);
  CHECK(imp.strn == 20 && imp.cons == 19 && imp.agil == 18);
  CHECK(imp.rflx == 17 && imp.mind == 16 && imp.luck == 15);
  CHECK(imp.item_count == 1 && imp.items[0].class_id == 1 &&
        imp.items[0].type_id == 0x00380007u);
  CHECK(imp.has_equipment == 1);

  struct rvn_mp_session s;
  CHECK(rvn_mp_session_init(&s, &test_module, NULL, 1) == 0);
  s.opts.access = RVN_MP_ACCESS_GUEST;
  CHECK(rvn_mp_seat_assign(&s, 0, &imp, 0) != 0);
  s.opts.access = RVN_MP_ACCESS_VALIDATE;
  CHECK(rvn_mp_seat_assign(&s, 0, &imp, 0) != 0);
  s.opts.access = RVN_MP_ACCESS_OPEN;
  CHECK(rvn_mp_seat_assign(&s, 0, &imp, 0) == 0);
  CHECK(rvn_mp_session_begin(&s, wm, 640, 480) == 0);
  CHECK(s.coop.seats[0].hp == 220 && s.coop.seats[0].mana == 170 &&
        s.coop.seats[0].stamina == 103);

  char dir[sizeof RVN_TEST_TMP_DIR + 40], path[sizeof dir + 32];
  make_tmp_dir(dir, sizeof dir, "mp-chr");
  int n = snprintf(path, sizeof path, "%s/import.rvnc", dir);
  CHECK(n > 0 && (size_t)n < sizeof path);
  CHECK(rvn_mp_char_save_file(&imp, path) == 0);
  CHECK(rvn_mp_char_load_file(path, &imp_rt) == 0);
  CHECK(imp_rt.host_validated == 0);
  CHECK(strcmp(imp_rt.name, imp.name) == 0);
  CHECK(strcmp(imp_rt.archetype, imp.archetype) == 0);
  CHECK(imp_rt.level == imp.level && imp_rt.exp == imp.exp && imp_rt.gold == imp.gold);
  CHECK(imp_rt.base_hp == imp.base_hp && imp_rt.base_mana == imp.base_mana &&
        imp_rt.base_stamina == imp.base_stamina);
  CHECK(imp_rt.strn == imp.strn && imp_rt.cons == imp.cons && imp_rt.agil == imp.agil);
  CHECK(imp_rt.rflx == imp.rflx && imp_rt.mind == imp.mind && imp_rt.luck == imp.luck);
  CHECK(imp_rt.has_equipment == imp.has_equipment &&
        imp_rt.chr_source_hash == imp.chr_source_hash);
  CHECK(imp_rt.item_count == imp.item_count &&
        imp_rt.items[0].class_id == imp.items[0].class_id &&
        imp_rt.items[0].type_id == imp.items[0].type_id &&
        imp_rt.items[0].amount == imp.items[0].amount);
  remove_session_dir(dir);
}

int main(int argc, char **argv)
{
  struct rvn_walkmap wm;
  make_flat_walkmap(&wm);
  test_module_and_rules(&wm);
  test_persistence_and_trace(&wm);
  test_chr_import(&wm);
  test_chr_export();
  rvn_walkmap_free(&wm);
  const char *owner = getenv("RVN_OWNER_DIR");
  if ((owner == NULL || *owner == '\0') && argc > 1)
    owner = argv[1];
  if (owner != NULL && *owner != '\0')
    owner_gate(owner);
  return EXIT_SUCCESS;
}
