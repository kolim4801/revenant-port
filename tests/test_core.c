/* SPDX-License-Identifier: GPL-3.0-or-later */
/* L0-2 core gate: logging levels/filter, bounded INI settings (parse,
 * lookup, malformed/overflow counting, clamped app overlay) and the pure
 * fixed-tick clock contract (exact long-term rate, catch-up, no drift).
 * Plain C11, no framework: CHECK returns nonzero on first failure
 * (NDEBUG-safe, unlike assert()). */
#define _GNU_SOURCE /* O_NOFOLLOW + fdopen under strict -std=c11 */
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "core/core.h"

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
      return 1;                                                        \
    }                                                                  \
  } while (0)

/* Per-process unique name (parallel runs cannot collide) opened with
 * O_NOFOLLOW (a planted symlink is refused, not followed). */
static const char *tmp_dir(void)
{
  const char *tmp = getenv("TMPDIR");

  return tmp && *tmp ? tmp : "/var/tmp";
}

static const char *ini_path(void)
{
  static char p[300];

  snprintf(p, sizeof p, "%s/rvn-test-core-%ld.ini", tmp_dir(),
           (long)getpid());
  return p;
}

/* Anonymous read/write sink like tmpfile(), but guaranteed under TMPDIR —
 * glibc tmpfile() would create it in /tmp, which is forbidden (D-006). */
static FILE *log_sink(void)
{
  char p[300];
  FILE *f;
  int fd;

  snprintf(p, sizeof p, "%s/rvn-test-log-%ld.tmp", tmp_dir(), (long)getpid());
  fd = open(p, O_RDWR | O_CREAT | O_EXCL, 0600);
  if (fd < 0)
    return NULL;
  unlink(p); /* stays anonymous while open */
  f = fdopen(fd, "w+");
  if (!f) {
    close(fd);
    return NULL;
  }
  return f;
}

static int write_ini(const char *text)
{
  int fd = open(ini_path(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
  FILE *f;

  if (fd < 0)
    return -1;
  f = fdopen(fd, "w");
  if (!f) {
    close(fd);
    return -1;
  }
  fputs(text, f);
  fclose(f);
  return 0;
}

/* Pump every due tick at `now`; bounded guard proves due() terminates. */
static uint64_t feed(struct rvn_tick_clock *c, uint64_t now)
{
  uint32_t guard = 0;

  while (rvn_tick_clock_due(c, now) == 1 && ++guard < 1000000u)
    ;
  return c->tick_index;
}

int main(void)
{
  static struct rvn_settings s;
  struct rvn_app_settings app;
  enum rvn_log_level lvl;

  CHECK(strcmp(rvn_core_component(), "core") == 0);

  /* --- logging: name/parse roundtrip ------------------------------------ */
  for (int i = 0; i <= (int)RVN_LOG_OFF; i++) {
    CHECK(rvn_log_level_parse(rvn_log_level_name((enum rvn_log_level)i),
                              &lvl) == 0);
    CHECK((int)lvl == i);
  }
  CHECK(rvn_log_level_parse("INFO", &lvl) == 0 && lvl == RVN_LOG_INFO);
  CHECK(rvn_log_level_parse("bogus", &lvl) == -1);
  CHECK(rvn_log_level_parse("", &lvl) == -1);

  /* --- logging: level filter on a caller-owned sink --------------------- */
  {
    FILE *f = log_sink();
    char buf[4096];
    size_t n;

    CHECK(f != NULL);
    rvn_log_init(RVN_LOG_WARN, f);
    rvn_log(RVN_LOG_ERROR, "tcat", "err_visible");
    rvn_log(RVN_LOG_INFO, "tcat", "info_hidden");
    rvn_log_set_level(RVN_LOG_DEBUG);
    rvn_log(RVN_LOG_DEBUG, "tcat", "dbg_visible");
    rvn_log(RVN_LOG_OFF, "tcat", "off_never"); /* OFF is a filter, not a level */
    rvn_log_close();
    rewind(f);
    n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = 0;
    fclose(f);
    CHECK(strstr(buf, "err_visible") != NULL);
    CHECK(strstr(buf, "dbg_visible") != NULL);
    CHECK(strstr(buf, "info_hidden") == NULL);
    CHECK(strstr(buf, "off_never") == NULL);
    CHECK(strstr(buf, "[error] tcat:") != NULL);
  }
  rvn_log_init(RVN_LOG_INFO, NULL); /* restore defaults for later WARNs */

  /* --- settings: parse semantics ---------------------------------------- */
  CHECK(write_ini("; full comment\n"
                  "# also comment\n"
                  "[Video]\n"
                  "Width = 1280  ; trailing comment\n"
                  "height=720\t# tab-space hash\n"
                  "title = \" revenant kept \" ; after quote\n"
                  "scale = 1.5\n"
                  "[ sim ]\n"
                  "tick_rate = 45\n"
                  "[log]\n"
                  "level = WARN\n"
                  "verbose = on\n"
                  "\n"
                  "garbage line without equals\n"
                  "= emptykey\n"
                  "[video]\n"
                  "width = 640\n") == 0);
  CHECK(rvn_settings_load(ini_path(), &s, NULL, 0) == 0);
  CHECK(s.count == 7); /* 8 lines minus the width duplicate */
  CHECK(s.malformed == 2);
  CHECK(s.overflow == 0);
  CHECK(rvn_settings_geti(&s, "video", "width", -1) == 640); /* last wins */
  CHECK(rvn_settings_geti(&s, "VIDEO", "HEIGHT", -1) == 720); /* case-insensitive */
  CHECK(strcmp(rvn_settings_get(&s, "video", "title", "?"),
               " revenant kept ") == 0);
  CHECK(rvn_settings_getf(&s, "video", "scale", 0.0) > 1.499 &&
        rvn_settings_getf(&s, "video", "scale", 0.0) < 1.501);
  CHECK(rvn_settings_geti(&s, "sim", "tick_rate", -1) == 45);
  CHECK(strcmp(rvn_settings_get(&s, "log", "level", "?"), "WARN") == 0);
  CHECK(rvn_settings_getb(&s, "log", "verbose", 0) == 1);
  CHECK(rvn_settings_geti(&s, "sim", "missing", 7) == 7); /* default passthrough */
  CHECK(rvn_settings_geti(&s, "video", "title", 9) == 9); /* non-int => default */
  CHECK(rvn_settings_getb(&s, "video", "scale", 1) == 1); /* non-bool => default */

  /* --- settings: garbage after ']' makes the header malformed ------------ */
  CHECK(write_ini("[video]garbage\nwidth=800\n") == 0);
  CHECK(rvn_settings_load(ini_path(), &s, NULL, 0) == 0);
  CHECK(s.malformed == 1);
  CHECK(s.count == 1); /* width lands in the untouched root section */
  CHECK(rvn_settings_geti(&s, "video", "width", -1) == -1);
  CHECK(write_ini("[video] ; legal trailing comment\nwidth=800\n") == 0);
  CHECK(rvn_settings_load(ini_path(), &s, NULL, 0) == 0);
  CHECK(s.malformed == 0);
  CHECK(rvn_settings_geti(&s, "video", "width", -1) == 800);

  /* --- settings: broken quoting is malformed, never silently truncated --- */
  CHECK(write_ini("[q]\nok = \"kept\"\n"
                  "unterminated = \"lost\n"
                  "trailing = \"800\"junk\n"
                  "after = \"x\" ; fine\n") == 0);
  CHECK(rvn_settings_load(ini_path(), &s, NULL, 0) == 0);
  CHECK(s.malformed == 2);
  CHECK(s.count == 2);
  CHECK(strcmp(rvn_settings_get(&s, "q", "ok", "?"), "kept") == 0);
  CHECK(rvn_settings_get(&s, "q", "unterminated", "d") == NULL ||
        strcmp(rvn_settings_get(&s, "q", "unterminated", "d"), "d") == 0);
  CHECK(strcmp(rvn_settings_get(&s, "q", "trailing", "d"), "d") == 0);
  CHECK(strcmp(rvn_settings_get(&s, "q", "after", "?"), "x") == 0);

  /* --- settings: an embedded NUL drops the whole physical line ----------- */
  {
    static const char blob[] = "[n]\nok = 1\nab = 1\0cd = 2\nafter = 3\n";
    int fd = open(ini_path(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);

    CHECK(fd >= 0);
    CHECK((size_t)write(fd, blob, sizeof blob - 1) == sizeof blob - 1);
    close(fd);
    CHECK(rvn_settings_load(ini_path(), &s, NULL, 0) == 0);
    CHECK(s.malformed == 1);
    CHECK(rvn_settings_geti(&s, "n", "ok", -1) == 1);
    CHECK(rvn_settings_geti(&s, "n", "after", -1) == 3); /* later lines intact */
    CHECK(rvn_settings_geti(&s, "n", "ab", -1) == -1);   /* NUL line dropped */

    /* A NUL-only final line without '\n' is still a malformed line. */
    CHECK(write_ini("[n]\nok = 1\n") == 0);
    {
      int fd = open(ini_path(), O_WRONLY | O_APPEND);
      CHECK(fd >= 0);
      CHECK(write(fd, "\0", 1) == 1);
      close(fd);
    }
    CHECK(rvn_settings_load(ini_path(), &s, NULL, 0) == 0);
    CHECK(s.malformed == 1);
    CHECK(rvn_settings_geti(&s, "n", "ok", -1) == 1);
  }

  /* --- settings: 512 chars is the last accepted line length -------------- */
  {
    char file[700];

    /* Value line alone: "v = abc" (7) + padding to exactly 512 chars. */
    snprintf(file, sizeof file, "[z]\nv = abc%505s\n", "");
    CHECK(write_ini(file) == 0);
    CHECK(rvn_settings_load(ini_path(), &s, NULL, 0) == 0);
    CHECK(s.malformed == 0);
    CHECK(strcmp(rvn_settings_get(&s, "z", "v", "?"), "abc") == 0);

    /* One character more (513) makes the whole physical line malformed. */
    snprintf(file, sizeof file, "[z2]\nv = abc%506s\n", "");
    CHECK(write_ini(file) == 0);
    CHECK(rvn_settings_load(ini_path(), &s, NULL, 0) == 0);
    CHECK(s.malformed == 1);
    CHECK(strcmp(rvn_settings_get(&s, "z2", "v", "?"), "?") == 0);
  }

  /* --- settings: a final line without '\n' is still a valid line --------- */
  CHECK(write_ini("[t]\nfirst = 1\nlast = 7") == 0); /* no trailing newline */
  CHECK(rvn_settings_load(ini_path(), &s, NULL, 0) == 0);
  CHECK(s.count == 2 && s.malformed == 0);
  CHECK(rvn_settings_geti(&s, "t", "last", -1) == 7);
  CHECK(rvn_settings_geti(&s, "t", "first", -1) == 1);

  /* --- settings: overlong lines and table overflow are counted, not fatal */
  {
    char big[8192];
    int off = 0;

    off += snprintf(big + off, sizeof big - (size_t)off, "[big]\nhuge = ");
    for (int i = 0; i < (int)RVN_SETTINGS_MAX_LINE; i++)
      off += snprintf(big + off, sizeof big - (size_t)off, "x");
    off += snprintf(big + off, sizeof big - (size_t)off, "\n[cfg]\n");
    for (int i = 0; i < 104; i++)
      off += snprintf(big + off, sizeof big - (size_t)off, "k%d = %d\n", i, i);
    CHECK(write_ini(big) == 0);
    CHECK(rvn_settings_load(ini_path(), &s, NULL, 0) == 0);
    CHECK(s.malformed == 1); /* the overlong value line, swallowed whole */
    CHECK(s.count == RVN_SETTINGS_MAX_ENTRIES);
    CHECK(s.overflow == 104u - RVN_SETTINGS_MAX_ENTRIES);
    CHECK(rvn_settings_geti(&s, "cfg", "k0", -1) == 0); /* first kept */
    CHECK(rvn_settings_geti(&s, "cfg", "k103", -1) == -1); /* dropped */
  }

  /* --- settings: unreadable file leaves a usable empty table ------------ */
  CHECK(rvn_settings_load("/nonexistent/rvn/dir/x.ini", &s, NULL, 0) == -1);
  {
    char err[64];
    CHECK(rvn_settings_load("/nonexistent/rvn/dir/x.ini", &s, err,
                            sizeof err) == -1);
    CHECK(err[0] != 0);
  }
  CHECK(s.count == 0);

  /* --- app overlay: defaults + clamped INI application ------------------- */
  rvn_app_settings_defaults(&app);
  CHECK(app.window_w == 640 && app.window_h == 480);
  CHECK(app.tick_rate == RVN_TICK_RATE_PROVISIONAL);
  CHECK(app.log_level == RVN_LOG_INFO && app.vsync == 1 && app.fullscreen == 0);
  CHECK(write_ini("[video]\nwidth=10000\nheight=100\nfullscreen=yes\n"
                  "[sim]\ntick_rate=999\n[log]\nlevel=debug\n") == 0);
  CHECK(rvn_settings_load(ini_path(), &s, NULL, 0) == 0);
  rvn_app_settings_apply_ini(&app, &s);
  CHECK(app.window_w == 4096 && app.window_h == 320); /* clamped */
  CHECK(app.tick_rate == 240);                         /* clamped */
  CHECK(app.fullscreen == 1);
  CHECK(app.log_level == RVN_LOG_DEBUG);
  CHECK(write_ini("[video]\nwidth=800\n[log]\nlevel=nonsense\n") == 0);
  CHECK(rvn_settings_load(ini_path(), &s, NULL, 0) == 0);
  rvn_app_settings_defaults(&app);
  rvn_app_settings_apply_ini(&app, &s);
  CHECK(app.window_w == 800 && app.window_h == 480);
  CHECK(app.log_level == RVN_LOG_INFO); /* unknown level keeps the default */

  /* --- tick clock: exact long-term rate across awkward rates ------------- */
  {
    static const uint32_t rates[] = { 30, 60, 250, 7, 1 };
    for (size_t r = 0; r < sizeof rates / sizeof rates[0]; r++) {
      struct rvn_tick_clock c;
      uint64_t prev_deadline;

      rvn_tick_clock_init(&c, rates[r]);
      CHECK(c.tick_index == 0 && c.next_deadline == 0);
      prev_deadline = c.next_deadline;
      /* Inclusive boundaries: after now = k seconds exactly k*rate + 1
       * ticks have run — deadlines are floor(i * 1e9 / rate). */
      for (uint64_t k = 0; k <= 4; k++) {
        CHECK(feed(&c, k * UINT64_C(1000000000)) ==
              k * (uint64_t)rates[r] + 1);
        CHECK(c.next_deadline >= prev_deadline);
        prev_deadline = c.next_deadline;
      }
      /* Sub-second boundary (rate 30): the first deadline after t=0 is
       * floor(1e9/30) = 33333333 ns — tick_index is 2 exactly there and
       * still 1 one nanosecond earlier (inclusive-deadline contract). */
      {
        struct rvn_tick_clock b;

        rvn_tick_clock_init(&b, 30);
        CHECK(feed(&b, UINT64_C(33333332)) == 1);
        CHECK(feed(&b, UINT64_C(33333333)) == 2);
      }
      /* A stall of exactly 5 s releases exactly 5 s worth of ticks — the
       * fractional carry keeps the long-term rate drift-free. */
      {
        uint64_t before = c.tick_index;
        uint64_t after =
            feed(&c, UINT64_C(9000000000)); /* 4 s -> 9 s in one jump */
        CHECK(after - before == 5 * (uint64_t)rates[r]);
      }
    }

    /* Raw stall burst: at now = 1 s (rate 30) exactly 31 ticks are due. */
    {
      struct rvn_tick_clock c;
      uint32_t due = 0;

      rvn_tick_clock_init(&c, 30);
      while (rvn_tick_clock_due(&c, UINT64_C(1000000000)) == 1)
        due++;
      CHECK(due == 31);
    }

    /* Resample after a guard trip: backlog dropped, pacing resumes one
     * interval past `now`, tick_index keeps counting. */
    {
      struct rvn_tick_clock c;
      uint64_t idx;

      rvn_tick_clock_init(&c, 30);
      feed(&c, UINT64_C(1000000000));
      idx = c.tick_index;
      rvn_tick_clock_resample(&c, UINT64_C(1000000000));
      CHECK(c.next_deadline >
            UINT64_C(1000000000)); /* re-anchored ahead of now */
      CHECK(rvn_tick_clock_due(&c, UINT64_C(1000000000)) == 0);
      CHECK(rvn_tick_clock_due(&c, c.next_deadline) == 1);
      CHECK(c.tick_index == idx + 1);
    }
  }

  unlink(ini_path());
  puts("core: log/settings/tick ok");
  return 0;
}
