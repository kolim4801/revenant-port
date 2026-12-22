/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "core/core.h"
#include "core/version.h"
#include "editor/editor.h"
#include "input/input.h"
#include "platform/platform.h"
#include "render/render.h"
#include "sim/catalog.h"
#include "sim/mp.h"
#include "sim/script.h"
#include "sim/sim.h"
#include "sim/world.h"
#include "ui/screen.h"
#include "ui/ui.h"
#include "vfs/vfs.h"

struct editor_options {
  const char *new_dir, *name, *open_path, *owner_dir;
  const char *save_dir, *package_path, *stage_dir, *settings_path;
  const char *validate_endless_path;
  const char *build_endless_rvm_path;
  int32_t level, sx, sy;
  uint64_t seed;
  uint32_t ticks; /* Zero means --ticks was omitted. */
  int validate, validate_endless, log_level_explicit;
  enum rvn_log_level log_level;
};

static void usage(FILE *out)
{
  fputs("Usage: revenant-editor [--new DIR | --open PATH]\n"
        "  [--name NAME] [--level N] [--sx N] [--sy N]\n"
        "  [--validate] [--data OWNER_DIR] [--save DIR] [--package OUT.rvm]\n"
        "  [--validate-endless [PATH]] [--build-endless-rvm OUT.rvm]\n"
        "  [--playtest STAGE_DIR] [--seed N] [--ticks N]\n"
        "  [--settings PATH] [--log-level L] [--help] [--version]\n", out);
}

static int parse_uint(const char *arg, uint64_t max, uint64_t *out)
{
  if (arg[0] < '0' || arg[0] > '9')
    return -1;

  char *end;
  errno = 0;
  uintmax_t value = strtoumax(arg, &end, 10);
  if (errno || *end || value > max)
    return -1;
  *out = (uint64_t)value;
  return 0;
}

/* Return 1 when help or version has already been printed. */
static int parse_options(int argc, char **argv, struct editor_options *opt)
{
  const struct {
    const char *flag;
    const char **dest;
  } strings[] = {
    {"--new", &opt->new_dir}, {"--name", &opt->name}, {"--open", &opt->open_path},
    {"--data", &opt->owner_dir}, {"--save", &opt->save_dir},
    {"--package", &opt->package_path}, {"--playtest", &opt->stage_dir},
    {"--settings", &opt->settings_path},
    {"--build-endless-rvm", &opt->build_endless_rvm_path},
  };
  const struct {
    const char *flag;
    int32_t *dest;
  } coordinates[] = {
    {"--level", &opt->level}, {"--sx", &opt->sx}, {"--sy", &opt->sy},
  };

  for (int i = 1; i < argc; ++i) {
    const char *flag = argv[i];
    if (strcmp(flag, "--help") == 0) {
      usage(stdout);
      return 1;
    }
    if (strcmp(flag, "--version") == 0) {
      puts("revenant-editor " RVN_VERSION_STR);
      return 1;
    }
    if (strcmp(flag, "--validate") == 0) {
      opt->validate = 1;
      continue;
    }
    if (strcmp(flag, "--validate-endless") == 0) {
      opt->validate_endless = 1;
      if (i + 1 < argc && argv[i + 1][0] && strncmp(argv[i + 1], "--", 2) != 0)
        opt->validate_endless_path = argv[++i];
      continue;
    }

    const char **string_dest = NULL;
    int32_t *coord_dest = NULL;
    for (size_t j = 0; j < sizeof strings / sizeof strings[0]; ++j)
      if (strcmp(flag, strings[j].flag) == 0)
        string_dest = strings[j].dest;
    for (size_t j = 0; j < sizeof coordinates / sizeof coordinates[0]; ++j)
      if (strcmp(flag, coordinates[j].flag) == 0)
        coord_dest = coordinates[j].dest;

    int seed_flag = strcmp(flag, "--seed") == 0;
    int ticks_flag = strcmp(flag, "--ticks") == 0;
    int log_flag = strcmp(flag, "--log-level") == 0;
    if (!string_dest && !coord_dest && !seed_flag && !ticks_flag && !log_flag) {
      fprintf(stderr, "revenant-editor: unknown option %s\n", flag);
      return -1;
    }
    if (++i == argc || !argv[i][0] || strncmp(argv[i], "--", 2) == 0) {
      fprintf(stderr, "revenant-editor: %s requires a value\n", flag);
      return -1;
    }
    const char *arg = argv[i];
    if (string_dest) {
      *string_dest = arg;
    } else if (log_flag) {
      if (rvn_log_level_parse(arg, &opt->log_level) != 0) {
        fprintf(stderr, "revenant-editor: invalid log level %s\n", arg);
        return -1;
      }
      opt->log_level_explicit = 1;
    } else {
      uint64_t value;
      uint64_t max = seed_flag ? UINT64_MAX : ticks_flag ? UINT32_MAX : INT32_MAX;
      if (parse_uint(arg, max, &value) != 0 || (ticks_flag && value == 0)) {
        fprintf(stderr, "revenant-editor: invalid number for %s: %s\n", flag, arg);
        return -1;
      }
      if (coord_dest)
        *coord_dest = (int32_t)value;
      else if (seed_flag)
        opt->seed = value;
      else
        opt->ticks = (uint32_t)value;
    }
  }

  if (opt->new_dir && opt->open_path) {
    fputs("revenant-editor: --new and --open are mutually exclusive\n", stderr);
    return -1;
  }
  if (!opt->new_dir && !opt->open_path && !opt->validate && !opt->validate_endless &&
      !opt->build_endless_rvm_path && !opt->save_dir && !opt->package_path &&
      !opt->stage_dir && !opt->ticks) {
    fputs("revenant-editor: specify at least one action\n", stderr);
    usage(stderr);
    return -1;
  }
  return 0;
}

static int check_editor(const char *action, enum rvn_editor_err err)
{
  if (err == RVN_EDITOR_OK)
    return 0;
  fprintf(stderr, "revenant-editor: %s: %s\n", action, rvn_editor_strerror(err));
  return -1;
}

static int create_doc(struct rvn_editor_doc *doc, const struct editor_options *opt)
{
  const int32_t center = 512;
  const int32_t max_sector = (INT32_MAX - center) / RVN_WORLD_SECTOR_SIZE;
  if (opt->sx > max_sector || opt->sy > max_sector) {
    fputs("revenant-editor: --sx or --sy exceeds the world coordinate range\n",
          stderr);
    return -1;
  }

  size_t name_len = strlen(opt->name);
  if (name_len >= RVN_MP_MAX_NAME) {
    fputs("revenant-editor: module name is too long\n", stderr);
    return -1;
  }
  struct rvn_mp_module *module = malloc(sizeof *module);
  if (!module)
    return check_editor("create module", RVN_EDITOR_ERR_OOM);
  rvn_mp_module_init(module);
  memcpy(module->dir_name, opt->name, name_len + 1);
  memcpy(module->display_name, opt->name, name_len + 1);
  module->flags = RVN_MP_MOD_SINGLEPLAYER | RVN_MP_MOD_MULTIPLAYER;
  module->startpos_count = 1;

  int32_t x = opt->sx * RVN_WORLD_SECTOR_SIZE + center;
  int32_t y = opt->sy * RVN_WORLD_SECTOR_SIZE + center;
  module->startpos[0] = (struct rvn_mp_startpos){
    .name = "Start", .level = opt->level, .point_count = 1,
    .points = {{.x = x, .y = y, .z = 0}},
  };
  const struct rvn_catalog_area area = {
    .name = "MainArea", .level = opt->level, .amb_light = 128,
    .amb_r = 200, .amb_g = 200, .amb_b = 200,
  };
  const struct rvn_catalog_location location = {
    .name = "Start", .level = opt->level, .x = x, .y = y, .z = 0,
  };

  enum rvn_editor_err err = rvn_editor_set_module(doc, module);
  free(module);
  if (check_editor("set module", err) ||
      check_editor("add sector", rvn_editor_doc_new_sector(doc, opt->level,
                                                         opt->sx, opt->sy, 15, NULL)) ||
      check_editor("add area", rvn_editor_set_area(doc, &area)) ||
      check_editor("add location", rvn_editor_set_location(doc, &location)))
    return -1;
  return check_editor("save new module", rvn_editor_save_dir(doc, opt->new_dir));
}

static int open_doc(struct rvn_editor_doc *doc, const char *path)
{
  struct stat st;
  if (stat(path, &st) != 0) {
    fprintf(stderr, "revenant-editor: %s: %s\n", path, strerror(errno));
    return -1;
  }
  if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) {
    fprintf(stderr, "revenant-editor: %s: expected a directory or archive\n", path);
    return -1;
  }

  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
  enum rvn_vfs_err err = S_ISDIR(st.st_mode) ? rvn_vfs_mount_dir(&vfs, path)
                                           : rvn_vfs_mount_zip(&vfs, path);
  int result = -1;
  if (err == RVN_VFS_OK)
    result = check_editor("load module", rvn_editor_doc_load_vfs(doc, &vfs));
  else
    fprintf(stderr, "revenant-editor: %s: %s\n", path, rvn_vfs_strerror(err));
  rvn_vfs_destroy(&vfs);
  return result;
}

static int playtest(const struct rvn_editor_doc *doc, const struct editor_options *opt)
{
  struct rvn_world *world = malloc(sizeof *world);
  struct rvn_catalog *mcat = malloc(sizeof *mcat);
  struct rvn_script_bank *scripts = malloc(sizeof *scripts);
  struct rvn_sim sim;
  int result = -1;

  if (!world || !mcat || !scripts) {
    fputs("revenant-editor: cannot allocate playtest state\n", stderr);
    goto cleanup;
  }
  rvn_world_init(world);
  rvn_catalog_init(mcat);
  rvn_script_bank_init(scripts);
  result = check_editor("playtest", rvn_editor_playtest_full(
      doc, opt->stage_dir, opt->level, opt->seed, world, mcat, scripts, &sim));
  if (result == 0) {
    uint32_t ticks = opt->ticks ? opt->ticks : 10;
    for (uint32_t i = 0; i < ticks; ++i)
      rvn_sim_tick(&sim);
    printf("EDITOR_PLAYTEST level=%d entities=%u ticks=%llu doc_hash=%016" PRIx64
           " sim_digest=%016" PRIx64 " OK\n",
           (int)opt->level, (unsigned)world->entity_count,
           (unsigned long long)sim.tick, rvn_editor_doc_content_hash(doc),
           rvn_sim_digest(&sim));
  }

  rvn_script_bank_free(scripts);
  rvn_catalog_free(mcat);
  rvn_world_free(world);
cleanup:
  free(scripts);
  free(mcat);
  free(world);
  return result;
}

static int render_smoke(const struct rvn_editor_doc *doc, uint32_t ticks,
                        const struct rvn_app_settings *app)
{
  struct rvn_present *pres = NULL;
  struct rvn_screen_mgr *screen = malloc(sizeof *screen);
  struct rvn_scene scene;
  struct rvn_frame fb = {0};
  struct rvn_ui_font font = {0};
  char err[256] = {0};
  int result = -1;

  if (!screen) {
    fputs("revenant-editor: cannot allocate editor screen\n", stderr);
    goto cleanup;
  }
  rvn_input_init();
  if (rvn_platform_boot(app, 1, err, sizeof err) != 0 ||
      rvn_present_init(&pres, rvn_platform_window(), RVN_BACKEND_AUTO,
                       (int)app->vsync, err, sizeof err) != 0) {
    fprintf(stderr, "revenant-editor: headless startup failed: %s\n", err);
    goto cleanup;
  }
  rvn_screen_init(screen, 640, 480);
  if (rvn_screen_replace(screen, RVN_SCREEN_EDITOR) != 0 ||
      rvn_scene_init(&scene, 640, 480, RVN_SCENE_PATTERN_TEST) != 0 ||
      rvn_frame_alloc(&fb, 640, 480) != 0 ||
      rvn_ui_font_init_builtin(&font) != 0) {
    fputs("revenant-editor: cannot initialize editor rendering\n", stderr);
    goto cleanup;
  }

  for (uint32_t i = 0; i < ticks; ++i) {
    scene.frame = i;
    if (rvn_scene_compose(&scene, &fb) != 0 ||
        rvn_screen_draw(screen, &fb, &font) != 0 ||
        rvn_present_frame(pres, &fb) != 0) {
      fprintf(stderr, "revenant-editor: rendering failed at frame %u\n", (unsigned)i);
      goto cleanup;
    }
  }
  uint64_t frames = rvn_present_frames(pres);
  if (frames != ticks) {
    fputs("revenant-editor: unexpected presented frame count\n", stderr);
    goto cleanup;
  }
  printf("EDITOR_RESULT ticks=%u frames=%llu doc_hash=%016" PRIx64 "\n",
         (unsigned)ticks, (unsigned long long)frames, rvn_editor_doc_content_hash(doc));
  result = 0;

cleanup:
  rvn_ui_font_free(&font);
  rvn_frame_free(&fb);
  rvn_present_shutdown(&pres);
  rvn_input_shutdown();
  rvn_platform_shutdown();
  free(screen);
  return result;
}

int main(int argc, char **argv)
{
  struct editor_options opt = {
    .name = "CustomMod", .seed = RVN_SIM_SEED_DEFAULT,
    .settings_path = "./revenant.ini",
  };
  struct rvn_editor_doc *doc = NULL;
  struct rvn_catalog *cat = NULL;
  int result = EXIT_FAILURE;

  rvn_log_init(RVN_LOG_INFO, stderr);
  int parsed = parse_options(argc, argv, &opt);
  if (parsed != 0) {
    if (parsed > 0)
      result = EXIT_SUCCESS;
    goto cleanup;
  }

  struct rvn_app_settings app;
  rvn_app_settings_defaults(&app);
  if (opt.ticks && !opt.stage_dir) {
    struct rvn_settings *ini = malloc(sizeof *ini);
    if (!ini) {
      fputs("revenant-editor: cannot allocate settings\n", stderr);
      goto cleanup;
    }
    char err[256];
    int loaded = rvn_settings_load(opt.settings_path, ini, err, sizeof err);
    rvn_app_settings_apply_ini(&app, ini);
    free(ini);
    rvn_log_set_level(opt.log_level_explicit ? opt.log_level : app.log_level);
    if (loaded != 0)
      rvn_log(RVN_LOG_WARN, "settings", "%s", err);
  } else if (opt.log_level_explicit) {
    rvn_log_set_level(opt.log_level);
  }

  int needs_doc = (!opt.validate_endless && (!opt.build_endless_rvm_path || opt.open_path)) ||
                  opt.new_dir || opt.validate || opt.save_dir || opt.package_path ||
                  opt.stage_dir || opt.ticks;
  if (needs_doc) {
    doc = malloc(sizeof *doc);
    if (!doc) {
      fputs("revenant-editor: cannot allocate document\n", stderr);
      goto cleanup;
    }
    rvn_editor_doc_init(doc);
  }

  if (opt.owner_dir) {
    cat = malloc(sizeof *cat);
    if (!cat) {
      fputs("revenant-editor: cannot allocate owner catalog\n", stderr);
      goto cleanup;
    }
    rvn_catalog_init(cat);
    enum rvn_catalog_err err = rvn_catalog_load_dir(opt.owner_dir, cat);
    if (err != RVN_CATALOG_OK) {
      fprintf(stderr, "revenant-editor: %s: %s\n", opt.owner_dir,
              rvn_catalog_strerror(err));
      goto cleanup;
    }
  }

  if ((opt.new_dir && create_doc(doc, &opt) != 0) ||
      (doc && opt.open_path && open_doc(doc, opt.open_path) != 0))
    goto cleanup;
  if (opt.validate) {
    if (check_editor("validate", rvn_editor_validate(doc, cat)) != 0)
      goto cleanup;
    printf("EDITOR_VALIDATE sectors=%u areas=%u exits=%u locations=%u scripts=%u"
           " hash=%016" PRIx64 " OK\n",
           (unsigned)doc->sector_count, (unsigned)doc->area_count,
           (unsigned)doc->exit_count, (unsigned)doc->location_count,
           (unsigned)doc->script_count, rvn_editor_doc_content_hash(doc));
  }
  if (opt.save_dir && check_editor("save", rvn_editor_save_dir(doc, opt.save_dir)) != 0)
    goto cleanup;
  if (opt.package_path &&
      check_editor("package", rvn_editor_package_rvm(doc, opt.package_path)) != 0)
    goto cleanup;
  if (opt.build_endless_rvm_path) {
    uint64_t pool_hash, man_digest;
    char diag[RVN_ENDLESS_DIAG_CAP];
    enum rvn_editor_err err = rvn_editor_build_endless_rvm(
        opt.build_endless_rvm_path, &pool_hash, &man_digest, diag, sizeof diag);
    if (err != RVN_EDITOR_OK) {
      fprintf(stderr, "revenant-editor: %s\n", diag[0] ? diag : rvn_editor_strerror(err));
      goto cleanup;
    }
    printf("EDITOR_ENDLESS_BUILD path=%s pool_hash=%016" PRIx64
           " manifest_digest=%016" PRIx64 " OK\n",
           opt.build_endless_rvm_path, pool_hash, man_digest);
  }
  if (opt.validate_endless) {
    const char *target = opt.validate_endless_path ? opt.validate_endless_path :
                         opt.open_path ? opt.open_path :
                         opt.package_path ? opt.package_path :
                         opt.save_dir ? opt.save_dir : opt.new_dir;
    if (!target) {
      fputs("revenant-editor: --validate-endless requires a pack path\n", stderr);
      usage(stderr);
      goto cleanup;
    }
    uint64_t pool_hash, man_digest;
    char diag[RVN_ENDLESS_DIAG_CAP];
    enum rvn_editor_err err = rvn_editor_validate_endless_pack(
        target, &pool_hash, &man_digest, diag, sizeof diag);
    if (err != RVN_EDITOR_OK) {
      fprintf(stderr, "revenant-editor: %s\n", diag[0] ? diag : rvn_editor_strerror(err));
      goto cleanup;
    }
    printf("EDITOR_ENDLESS_VALIDATE pool_hash=%016" PRIx64
           " manifest_digest=%016" PRIx64 " OK\n", pool_hash, man_digest);
  }
  if (opt.stage_dir) {
    if (playtest(doc, &opt) != 0)
      goto cleanup;
  } else if (opt.ticks && render_smoke(doc, opt.ticks, &app) != 0) {
    goto cleanup;
  }

  result = EXIT_SUCCESS;
cleanup:
  if (cat)
    rvn_catalog_free(cat);
  free(cat);
  if (doc)
    rvn_editor_doc_free(doc);
  free(doc);
  rvn_log_close();
  return result;
}
