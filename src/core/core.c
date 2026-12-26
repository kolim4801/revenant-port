/* SPDX-License-Identifier: GPL-3.0-or-later */
/* core: logging, bounded settings INI, the pure fixed-tick clock (L0-2) and
 * the determinism primitives — FNV-1a/64 state hashing and the seeded
 * splitmix64 sim RNG (L0-5, D-010). Checked math, stable IDs and
 * serialization arrive with their slices (MASTER-PLAN §6). */
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/core.h"

const char *rvn_core_component(void)
{
  return "core";
}

/* --- small helpers ------------------------------------------------------ */

static int rvn_str_caseeq(const char *a, const char *b)
{
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
      return 0;
    a++;
    b++;
  }
  return *a == *b;
}

/* --- logging ------------------------------------------------------------ */

static const char *const k_log_names[] = {
  "trace", "debug", "info", "warn", "error", "off",
};

static struct {
  int inited;
  FILE *sink; /* NULL => stderr */
  enum rvn_log_level lvl;
  uint64_t t0_ms;
} g_log;

static uint64_t now_ms(void)
{
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * UINT64_C(1000) +
         (uint64_t)ts.tv_nsec / UINT64_C(1000000);
}

void rvn_log_init(enum rvn_log_level lvl, FILE *sink)
{
  g_log.inited = 1;
  g_log.sink = sink;
  g_log.lvl = lvl;
  g_log.t0_ms = now_ms();
}

void rvn_log_close(void)
{
  /* Caller-owned sinks are flushed, never closed by core. */
  fflush(g_log.sink ? g_log.sink : stderr);
  g_log.inited = 0;
  g_log.sink = NULL;
}

enum rvn_log_level rvn_log_level_query(void)
{
  return g_log.lvl;
}

void rvn_log_set_level(enum rvn_log_level lvl)
{
  g_log.lvl = lvl;
}

const char *rvn_log_level_name(enum rvn_log_level lvl)
{
  if ((unsigned)lvl > (unsigned)RVN_LOG_OFF)
    return "?";
  return k_log_names[lvl];
}

int rvn_log_level_parse(const char *name, enum rvn_log_level *out)
{
  unsigned i;

  if (!name || !out)
    return -1;
  for (i = 0; i <= (unsigned)RVN_LOG_OFF; i++) {
    if (rvn_str_caseeq(name, k_log_names[i])) {
      *out = (enum rvn_log_level)i;
      return 0;
    }
  }
  return -1;
}

void rvn_logv(enum rvn_log_level lvl, const char *cat, const char *fmt,
              va_list ap)
{
  FILE *out;
  uint64_t ms;
  char buf[512];
  int n;

  if ((unsigned)lvl >= (unsigned)RVN_LOG_OFF)
    return; /* OFF is a filter setting, not a message level */
  if (!g_log.inited) {
    /* Safe pre-init defaults so library calls can log before main. */
    g_log.inited = 1;
    g_log.sink = NULL;
    g_log.lvl = RVN_LOG_INFO;
    g_log.t0_ms = now_ms();
  }
  if (lvl < g_log.lvl)
    return;
  out = g_log.sink ? g_log.sink : stderr;
  ms = now_ms() - g_log.t0_ms;
  n = vsnprintf(buf, sizeof buf, fmt, ap);
  if (n < 0)
    return;
  if ((size_t)n >= sizeof buf)
    n = (int)sizeof buf - 1; /* truncated, still one bounded line */
  fprintf(out, "%" PRIu64 ".%03" PRIu64 " [%-5s] %s: %s\n",
          ms / UINT64_C(1000), ms % UINT64_C(1000), k_log_names[lvl],
          cat ? cat : "core", buf);
  fflush(out);
}

void rvn_log(enum rvn_log_level lvl, const char *cat, const char *fmt, ...)
{
  va_list ap;

  va_start(ap, fmt);
  rvn_logv(lvl, cat, fmt, ap);
  va_end(ap);
}

/* --- settings INI ------------------------------------------------------- */

static char *trim(char *s)
{
  char *end;

  while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
    s++;
  end = s + strlen(s);
  while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' ||
                     end[-1] == '\n'))
    end--;
  *end = 0;
  return s;
}

static int copy_bounded(char *dst, size_t dstsz, const char *src)
{
  size_t n = strlen(src);

  if (n >= dstsz)
    return -1;
  memcpy(dst, src, n + 1);
  return 0;
}

/* Reads one physical line (up to '\n' or EOF) into buf, NUL-terminated.
 * Unlike fgets+strlen this sees embedded NUL bytes: such a line (and any
 * line longer than the buffer) is consumed whole and flagged so the caller
 * can drop it — one physical line can never become several apparent lines.
 * Returns 0 only at EOF before any character. */
static int read_line(FILE *f, char *buf, size_t bufsz, int *toolong,
                     int *embedded_nul)
{
  size_t n = 0;
  int ch = fgetc(f);

  *toolong = 0;
  *embedded_nul = 0;
  while (ch != EOF && ch != '\n') {
    if (ch == 0)
      *embedded_nul = 1;
    else if (n + 1 < bufsz)
      buf[n++] = (char)ch;
    else
      *toolong = 1;
    ch = fgetc(f);
  }
  buf[n] = 0;
  /* EOF only ends the stream if nothing at all was consumed: a final line
   * of just NUL bytes (or an overlong tail) consumed characters and must
   * still surface through the flags, not read as end-of-file. */
  return n != 0 || *toolong || *embedded_nul || ch != EOF;
}

int rvn_settings_load(const char *path, struct rvn_settings *out, char *err,
                      size_t errsz)
{
  FILE *f;
  /* Room for exactly RVN_SETTINGS_MAX_LINE characters plus the NUL: the
   * 513th character of a physical line makes it overlong (contract). */
  char line[RVN_SETTINGS_MAX_LINE + 1];
  char section[RVN_SETTINGS_MAX_NAME + 1] = "";

  if (err && errsz)
    err[0] = 0;
  if (!out) {
    if (err && errsz)
      snprintf(err, errsz, "settings: null out");
    return -1;
  }
  memset(out, 0, sizeof *out);
  if (!path) {
    if (err && errsz)
      snprintf(err, errsz, "settings: null path");
    return -1;
  }
  f = fopen(path, "r");
  if (!f) {
    if (err && errsz)
      snprintf(err, errsz, "cannot open '%s'", path);
    return -1;
  }

  for (;;) {
    char *p, *eq, *key, *val, *scan;
    int toolong, embedded_nul;
    uint32_t i;
    int reused;

    if (!read_line(f, line, sizeof line, &toolong, &embedded_nul))
      break;
    if (toolong || embedded_nul) {
      /* Overlong or NUL-bearing physical lines are consumed whole and
       * dropped — an embedded NUL must never split one physical line into
       * several apparent entries. */
      out->malformed++;
      continue;
    }
    p = trim(line);
    if (*p == 0 || *p == ';' || *p == '#')
      continue;
    if (*p == '[') {
      char *close = strchr(p, ']');
      char *name, *rest;
      if (!close) {
        out->malformed++;
        continue;
      }
      /* Garbage after the closing bracket makes the whole header malformed:
       * the previous section context stays in effect. */
      rest = trim(close + 1);
      if (*rest != 0 && *rest != ';' && *rest != '#') {
        out->malformed++;
        continue;
      }
      *close = 0;
      name = trim(p + 1);
      if (*name == 0 || copy_bounded(section, sizeof section, name) != 0) {
        out->malformed++;
        continue; /* keep the previous section context */
      }
      continue;
    }
    eq = strchr(p, '=');
    if (!eq) {
      out->malformed++;
      continue;
    }
    *eq = 0;
    key = trim(p);
    val = trim(eq + 1);
    if (*key == 0 || strlen(key) > RVN_SETTINGS_MAX_NAME) {
      out->malformed++;
      continue;
    }
    if (*val == '"') {
      /* Quoted: the content between the first quote pair, verbatim. An
       * unterminated quote or garbage after the closing quote makes the
       * whole line malformed — never silently truncating a value. */
      char *q = strchr(val + 1, '"');
      char *rest;
      if (!q) {
        out->malformed++;
        continue;
      }
      rest = trim(q + 1);
      if (*rest != 0 && *rest != ';' && *rest != '#') {
        out->malformed++;
        continue;
      }
      *q = 0;
      val = val + 1;
    } else {
      /* Unquoted: strip a trailing comment only after whitespace. */
      for (scan = val; *scan; scan++) {
        if ((*scan == ';' || *scan == '#') && scan > val &&
            (scan[-1] == ' ' || scan[-1] == '\t')) {
          *scan = 0;
          break;
        }
      }
      val = trim(val);
    }
    if (strlen(val) > RVN_SETTINGS_MAX_VALUE) {
      out->malformed++;
      continue;
    }

    /* Last occurrence of a pair wins; overwrite in place, no new slot. */
    reused = 0;
    for (i = 0; i < out->count; i++) {
      if (rvn_str_caseeq(out->e[i].section, section) &&
          rvn_str_caseeq(out->e[i].key, key)) {
        memcpy(out->e[i].value, val, strlen(val) + 1);
        reused = 1;
        break;
      }
    }
    if (!reused) {
      if (out->count >= RVN_SETTINGS_MAX_ENTRIES) {
        out->overflow++;
        continue;
      }
      strcpy(out->e[out->count].section, section);
      strcpy(out->e[out->count].key, key);
      strcpy(out->e[out->count].value, val);
      out->count++;
    }
  }
  if (ferror(f)) {
    if (err && errsz)
      snprintf(err, errsz, "read error on '%s'", path);
    fclose(f);
    return -1; /* entries parsed before the error remain in *out */
  }
  fclose(f);
  return 0;
}

static int valid_ini_name(const char *s)
{
  if (!s || !*s) return 0;
  size_t len = strlen(s);
  if (len > RVN_SETTINGS_MAX_NAME || s[0] == ' ' || s[0] == '\t' ||
      s[len - 1] == ' ' || s[len - 1] == '\t') return 0;
  for (size_t i = 0; i < len; ++i) {
    unsigned char c = (unsigned char)s[i];
    if (c < 0x20 || c == 0x7f || c == '[' || c == ']' || c == '=' ||
        c == ';' || c == '#') return 0;
  }
  return 1;
}

static int valid_ini_value(const char *s)
{
  if (!s) return 0;
  size_t len = strlen(s);
  if (len > RVN_SETTINGS_MAX_VALUE) return 0;
  for (size_t i = 0; i < len; ++i) {
    unsigned char c = (unsigned char)s[i];
    if ((c < 0x20 && c != '\t') || c == 0x7f || c == '"') return 0;
  }
  return 1;
}

static int value_needs_quotes(const char *s)
{
  size_t len = strlen(s);
  return (len && (s[0] == ' ' || s[0] == '\t' || s[len - 1] == ' ' ||
                  s[len - 1] == '\t')) || strchr(s, ';') || strchr(s, '#');
}

int rvn_settings_set(struct rvn_settings *s, const char *section, const char *key,
                     const char *value)
{
  uint32_t i;
  if (!s || !valid_ini_name(section) || !valid_ini_name(key) ||
      !valid_ini_value(value) || s->count > RVN_SETTINGS_MAX_ENTRIES)
    return -1;
  for (i = 0; i < s->count; ++i)
    if (rvn_str_caseeq(s->e[i].section, section) && rvn_str_caseeq(s->e[i].key, key))
      break;
  if (i == s->count) {
    if (s->count == RVN_SETTINGS_MAX_ENTRIES) return -1;
    strcpy(s->e[i].section, section);
    strcpy(s->e[i].key, key);
    ++s->count;
  }
  memmove(s->e[i].value, value, strlen(value) + 1);
  return 0;
}

int rvn_settings_save(const char *path, const struct rvn_settings *s)
{
  if (!path || !*path || !s || s->count > RVN_SETTINGS_MAX_ENTRIES) return -1;
  for (uint32_t i = 0; i < s->count; ++i) {
    const struct rvn_settings_entry *e = &s->e[i];
    if (!memchr(e->section, 0, sizeof e->section) ||
        !memchr(e->key, 0, sizeof e->key) ||
        !memchr(e->value, 0, sizeof e->value) ||
        !valid_ini_name(e->section) || !valid_ini_name(e->key) ||
        !valid_ini_value(e->value)) return -1;
  }
  size_t len = strlen(path);
  if (len > SIZE_MAX - 8) return -1;
  char *tmp = malloc(len + 8);
  if (!tmp) return -1;
  memcpy(tmp, path, len);
  memcpy(tmp + len, ".XXXXXX", 8);
  int fd = mkstemp(tmp);
  if (fd < 0) { free(tmp); return -1; }
  FILE *f = fdopen(fd, "w");
  if (!f) { close(fd); unlink(tmp); free(tmp); return -1; }
  int ok = 1;
  for (uint32_t i = 0; ok && i < s->count; ++i) {
    uint32_t j;
    for (j = 0; j < i; ++j)
      if (rvn_str_caseeq(s->e[i].section, s->e[j].section)) break;
    if (j != i) continue;
    if (fprintf(f, "%s[%s]\n", i ? "\n" : "", s->e[i].section) < 0) { ok = 0; break; }
    for (j = i; ok && j < s->count; ++j) {
      if (rvn_str_caseeq(s->e[i].section, s->e[j].section)) {
        const char *val = s->e[j].value;
        if (fprintf(f, value_needs_quotes(val) ? "%s = \"%s\"\n" : "%s = %s\n",
                    s->e[j].key, val) < 0) ok = 0;
      }
    }
  }
  if (fclose(f) != 0) ok = 0;
  if (ok && rename(tmp, path) != 0) ok = 0;
  if (!ok) unlink(tmp);
  free(tmp);
  return ok ? 0 : -1;
}

const char *rvn_settings_get(const struct rvn_settings *s, const char *section,
                             const char *key, const char *defval)
{
  uint32_t i;

  if (!s || !section || !key)
    return defval;
  for (i = 0; i < s->count; i++) {
    if (rvn_str_caseeq(s->e[i].section, section) &&
        rvn_str_caseeq(s->e[i].key, key))
      return s->e[i].value;
  }
  return defval;
}

long rvn_settings_geti(const struct rvn_settings *s, const char *section,
                       const char *key, long defval)
{
  const char *v = rvn_settings_get(s, section, key, NULL);
  char *end;
  long r;

  if (!v || !*v)
    return defval;
  r = strtol(v, &end, 10);
  if (end == v)
    return defval;
  while (*end == ' ' || *end == '\t')
    end++;
  return *end == 0 ? r : defval;
}

double rvn_settings_getf(const struct rvn_settings *s, const char *section,
                         const char *key, double defval)
{
  const char *v = rvn_settings_get(s, section, key, NULL);
  char *end;
  double r;

  if (!v || !*v)
    return defval;
  r = strtod(v, &end);
  if (end == v)
    return defval;
  while (*end == ' ' || *end == '\t')
    end++;
  return *end == 0 ? r : defval;
}

int rvn_settings_getb(const struct rvn_settings *s, const char *section,
                      const char *key, int defval)
{
  const char *v = rvn_settings_get(s, section, key, NULL);

  if (!v || !*v)
    return defval;
  if (rvn_str_caseeq(v, "1") || rvn_str_caseeq(v, "true") ||
      rvn_str_caseeq(v, "yes") || rvn_str_caseeq(v, "on"))
    return 1;
  if (rvn_str_caseeq(v, "0") || rvn_str_caseeq(v, "false") ||
      rvn_str_caseeq(v, "no") || rvn_str_caseeq(v, "off"))
    return 0;
  return defval;
}

/* --- app settings overlay ----------------------------------------------- */

static long clamp_l(long v, long lo, long hi, const char *what)
{
  if (v < lo) {
    rvn_log(RVN_LOG_WARN, "settings", "%s %ld below %ld — clamped", what, v, lo);
    return lo;
  }
  if (v > hi) {
    rvn_log(RVN_LOG_WARN, "settings", "%s %ld above %ld — clamped", what, v, hi);
    return hi;
  }
  return v;
}

void rvn_app_settings_defaults(struct rvn_app_settings *as)
{
  as->window_w = 640;
  as->window_h = 480;
  as->fullscreen = 0;
  as->vsync = 1;
  as->tick_rate = RVN_TICK_RATE_PROVISIONAL;
  as->log_level = RVN_LOG_INFO;
}

void rvn_app_settings_apply_ini(struct rvn_app_settings *as,
                                const struct rvn_settings *ini)
{
  const char *lvl;

  if (!ini || ini->count == 0)
    return;
  if (ini->malformed || ini->overflow)
    rvn_log(RVN_LOG_WARN, "settings",
            "ini had %u malformed line(s) and %u overflow(s) — skipped",
            ini->malformed, ini->overflow);
  as->window_w =
      clamp_l(rvn_settings_geti(ini, "video", "width", as->window_w), 320, 4096,
              "video width");
  as->window_h = clamp_l(rvn_settings_geti(ini, "video", "height", as->window_h),
                         320, 4096, "video height");
  as->fullscreen = rvn_settings_getb(ini, "video", "fullscreen", as->fullscreen);
  as->vsync = rvn_settings_getb(ini, "video", "vsync", as->vsync);
  as->tick_rate =
      clamp_l(rvn_settings_geti(ini, "sim", "tick_rate", as->tick_rate), 1, 240,
              "sim tick_rate");
  lvl = rvn_settings_get(ini, "log", "level", NULL);
  if (lvl && *lvl) {
    enum rvn_log_level parsed;
    if (rvn_log_level_parse(lvl, &parsed) == 0)
      as->log_level = parsed;
    else
      rvn_log(RVN_LOG_WARN, "settings", "log level '%s' unknown — keeping %s",
              lvl, rvn_log_level_name(as->log_level));
  }
}

/* --- fixed-tick clock ---------------------------------------------------- */

void rvn_tick_clock_init(struct rvn_tick_clock *c, uint32_t rate)
{
  if (rate == 0)
    rate = 1; /* caller bug guard: never divide by zero */
  c->rate = rate;
  c->ns_per_tick = UINT64_C(1000000000) / rate;
  c->ns_frac = UINT64_C(1000000000) % rate;
  c->carry = 0;
  c->next_deadline = 0;
  c->tick_index = 0;
}

int rvn_tick_clock_due(struct rvn_tick_clock *c, uint64_t now_ns)
{
  if (now_ns < c->next_deadline)
    return 0;
  /* Due: execute one tick, then schedule the next deadline. The fractional
   * carry makes the i-th deadline exactly floor(i * 1e9 / rate), so the
   * long-term rate is exact instead of drifting by the floor remainder. */
  c->tick_index++;
  c->next_deadline += c->ns_per_tick;
  c->carry += c->ns_frac;
  if (c->carry >= c->rate) {
    c->next_deadline += 1;
    c->carry -= c->rate;
  }
  return 1;
}

void rvn_tick_clock_resample(struct rvn_tick_clock *c, uint64_t now_ns)
{
  c->next_deadline = now_ns + c->ns_per_tick;
  c->carry = 0;
}

/* --- FNV-1a/64 state hashing (L0-5) -------------------------------------- */

void rvn_hash_init(struct rvn_hash *hs)
{
  if (hs)
    hs->h = RVN_FNV1A64_BASIS;
}

void rvn_hash_bytes(struct rvn_hash *hs, const void *p, size_t n)
{
  const uint8_t *b = p;

  if (!hs)
    return;
  if (!b)
    n = 0; /* defensive: nothing to fold, never dereference */
  for (size_t i = 0; i < n; i++) {
    hs->h ^= b[i];
    hs->h *= RVN_FNV1A64_PRIME;
  }
}

void rvn_hash_u16(struct rvn_hash *hs, uint16_t v)
{
  uint8_t le[2] = { (uint8_t)v, (uint8_t)(v >> 8) };

  rvn_hash_bytes(hs, le, sizeof le);
}

void rvn_hash_u32(struct rvn_hash *hs, uint32_t v)
{
  uint8_t le[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
                    (uint8_t)(v >> 24) };

  rvn_hash_bytes(hs, le, sizeof le);
}

void rvn_hash_u64(struct rvn_hash *hs, uint64_t v)
{
  uint8_t le[8] = { (uint8_t)v,        (uint8_t)(v >> 8),  (uint8_t)(v >> 16),
                    (uint8_t)(v >> 24), (uint8_t)(v >> 32), (uint8_t)(v >> 40),
                    (uint8_t)(v >> 48), (uint8_t)(v >> 56) };

  rvn_hash_bytes(hs, le, sizeof le);
}

uint64_t rvn_hash_digest(const struct rvn_hash *hs)
{
  return hs ? hs->h : RVN_FNV1A64_BASIS;
}

/* --- seeded sim RNG (L0-5) ----------------------------------------------- */

/* mix64 finalizer (splitmix64, public-domain reference constants). */
static uint64_t mix64(uint64_t z)
{
  z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
  return z ^ (z >> 31);
}

void rvn_rng_seed(struct rvn_rng *r, uint64_t seed)
{
  if (r)
    r->state = seed;
}

uint64_t rvn_rng_next(struct rvn_rng *r)
{
  if (!r)
    return 0;
  r->state += UINT64_C(0x9e3779b97f4a7c15); /* golden gamma step */
  return mix64(r->state);
}

uint32_t rvn_rng_below(struct rvn_rng *r, uint32_t bound)
{
  /* Rejection zone: everything at or above the largest multiple of bound
   * that fits 2^32 — every residue class stays exactly equiprobable, which
   * plain modulo would not guarantee (sim parity, D-010). */
  uint64_t limit;
  uint32_t v;

  if (!r || bound == 0)
    return 0;
  limit = ((uint64_t)1 << 32) / bound * bound;
  do {
    v = (uint32_t)(rvn_rng_next(r) >> 32);
  } while ((uint64_t)v >= limit);
  return v % bound;
}
