/* SPDX-License-Identifier: GPL-3.0-or-later */
/* core: Checked math, allocation budgets, stable IDs, logging, tick clock, seeded RNG, hashing, settings and serialization primitives (MASTER-PLAN §6). */
#ifndef RVN_CORE_H
#define RVN_CORE_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* Component identity — one per src/ module (family convention swat3-port L0-1). */
const char *rvn_core_component(void);

/* --- Logging (L0-2) ------------------------------------------------------
 * Single sink (default stderr), level-filtered, no allocation. L0 engine is
 * single-threaded; locking arrives with the first worker thread. Timestamps
 * are monotonic seconds relative to rvn_log_init — never sim input. */
enum rvn_log_level {
  RVN_LOG_TRACE = 0,
  RVN_LOG_DEBUG = 1,
  RVN_LOG_INFO = 2,
  RVN_LOG_WARN = 3,
  RVN_LOG_ERROR = 4,
  RVN_LOG_OFF = 5,
};

void rvn_log_init(enum rvn_log_level lvl, FILE *sink); /* sink NULL => stderr */
void rvn_log_close(void);
enum rvn_log_level rvn_log_level_query(void);
void rvn_log_set_level(enum rvn_log_level lvl);
void rvn_log(enum rvn_log_level lvl, const char *cat, const char *fmt, ...);
void rvn_logv(enum rvn_log_level lvl, const char *cat, const char *fmt,
              va_list ap);
/* "trace|debug|info|warn|error|off", case-insensitive; 0 on match. */
int rvn_log_level_parse(const char *name, enum rvn_log_level *out);
const char *rvn_log_level_name(enum rvn_log_level lvl);

/* --- Settings: bounded INI reader (L0-2) ----------------------------------
 * Fixed-size tables, no dynamic allocation (VIM1S budgets, MASTER-PLAN §7).
 * Semantics: `[section]` headers, `key = value`, `;`/`#` comments (full-line
 * and trailing after whitespace), one pair of surrounding double quotes
 * stripped. Section/key lookup is case-insensitive. Oversized or malformed
 * lines are counted and skipped — parsing can never overflow or abort. */
#define RVN_SETTINGS_MAX_ENTRIES 96u
#define RVN_SETTINGS_MAX_NAME 24u
#define RVN_SETTINGS_MAX_VALUE 64u
#define RVN_SETTINGS_MAX_LINE 512u

struct rvn_settings_entry {
  char section[RVN_SETTINGS_MAX_NAME + 1];
  char key[RVN_SETTINGS_MAX_NAME + 1];
  char value[RVN_SETTINGS_MAX_VALUE + 1];
};

struct rvn_settings {
  uint32_t count;    /* entries in use */
  uint32_t malformed; /* lines skipped: no '=', oversized, garbage */
  uint32_t overflow; /* entries dropped because the table was full */
  struct rvn_settings_entry e[RVN_SETTINGS_MAX_ENTRIES];
};

/* Loads path into out (zeroed first). Returns 0 on success; -1 if the file
 * cannot be opened or read (err gets a bounded message) — *out stays valid
 * (entries parsed before a read error remain) so callers can fall back to
 * defaults. A final line without a trailing newline is still a valid line. */
int rvn_settings_load(const char *path, struct rvn_settings *out, char *err,
                      size_t errsz);
int rvn_settings_set(struct rvn_settings *s, const char *section, const char *key,
                     const char *value);
int rvn_settings_save(const char *path, const struct rvn_settings *s);
const char *rvn_settings_get(const struct rvn_settings *s, const char *section,
                             const char *key, const char *defval);
long rvn_settings_geti(const struct rvn_settings *s, const char *section,
                       const char *key, long defval);
double rvn_settings_getf(const struct rvn_settings *s, const char *section,
                         const char *key, double defval);
/* true/false/yes/no/on/off/1/0 (case-insensitive); anything else => defval. */
int rvn_settings_getb(const struct rvn_settings *s, const char *section,
                      const char *key, int defval);

/* App-level settings: defaults plus a clamped [video]/[sim]/[log] overlay. */
struct rvn_app_settings {
  long window_w, window_h; /* 320..4096 */
  long fullscreen;         /* 0/1 */
  long vsync;              /* 0/1; consumed by the render slice (L0-3) */
  long tick_rate;          /* 1..240; provisional default 30 (D-010, OPEN-016) */
  enum rvn_log_level log_level;
};

void rvn_app_settings_defaults(struct rvn_app_settings *as);
void rvn_app_settings_apply_ini(struct rvn_app_settings *as,
                                const struct rvn_settings *ini);

/* --- Fixed-tick clock (L0-2) ----------------------------------------------
 * Pure integer time bookkeeping — no wall clock inside. 30 ticks/s is the
 * provisional synthetic-test rate only (D-010); the original's real timing
 * is resolved by OWN-2 under OPEN-016 before gameplay constants freeze. */
#define RVN_TICK_RATE_PROVISIONAL 30u
#define RVN_TICK_CATCHUP_MAX 5u /* spiral-of-death guard per pump */

struct rvn_tick_clock {
  uint32_t rate;
  uint64_t ns_per_tick;   /* 1e9 / rate, floor part */
  uint64_t ns_frac;       /* 1e9 % rate */
  uint64_t carry;         /* fractional accumulator: exact long-term rate */
  uint64_t next_deadline; /* absolute ns of the next due tick */
  uint64_t tick_index;    /* ticks executed so far */
};

void rvn_tick_clock_init(struct rvn_tick_clock *c, uint32_t rate);
/* If now_ns reached next_deadline, executes one tick (tick_index++,
 * schedules the next deadline) and returns 1; else returns 0. Callers pump
 * until 0 or the catch-up guard trips. Contract: the i-th tick (0-based)
 * runs exactly when floor(i * 1e9 / rate) <= now_ns, so after monotonically
 * fed samples tick_index == ceil((now_ns + 1) * rate / 1e9); at whole
 * seconds (now_ns = k * 1e9) that is exactly k * rate + 1 ticks. Identical
 * inputs, identical ticks — deadlines never drift (exact-rate carry). */
int rvn_tick_clock_due(struct rvn_tick_clock *c, uint64_t now_ns);
/* Spiral-of-death exit: after a catch-up guard trip, clamp the schedule to
 * one full interval past now_ns (accumulated backlog is dropped, tick_index
 * keeps counting) so pacing can resume. Pure bookkeeping, no wall clock. */
void rvn_tick_clock_resample(struct rvn_tick_clock *c, uint64_t now_ns);

/* --- FNV-1a/64 state hashing (L0-5, D-010) --------------------------------
 * The canonical digest for replay and parity gates: identical byte streams
 * hash identically on every architecture, and the integer folding helpers
 * serialize little-endian so a digest taken on x86_64 matches the VIM1S
 * ARM64 board smoke (L0-7) without caring about the host layout. */
struct rvn_hash {
  uint64_t h;
};

#define RVN_FNV1A64_BASIS UINT64_C(0xcbf29ce484222325)
#define RVN_FNV1A64_PRIME UINT64_C(0x100000001b3)

void rvn_hash_init(struct rvn_hash *hs);
/* Folds n bytes (p NULL with n > 0 folds nothing — defensive, never UB). */
void rvn_hash_bytes(struct rvn_hash *hs, const void *p, size_t n);
/* Canonical little-endian integer folding (2/4/8 bytes, LSB first). */
void rvn_hash_u16(struct rvn_hash *hs, uint16_t v);
void rvn_hash_u32(struct rvn_hash *hs, uint32_t v);
void rvn_hash_u64(struct rvn_hash *hs, uint64_t v);
uint64_t rvn_hash_digest(const struct rvn_hash *hs);

/* --- Seeded sim RNG (L0-5, D-010) ------------------------------------------
 * splitmix64 (Steele/Marsaglia/xorshift line, public domain): one 64-bit
 * state advanced by the golden gamma, output run through the mix64
 * finalizer. Fully specified by the seed — no wall clock, no address
 * entropy, no rand()/arc4rand anywhere in sim paths (AGENTS.md rule 6).
 * The state is serializable state: folding it into a digest snapshots the
 * stream position exactly. */
struct rvn_rng {
  uint64_t state;
};

void rvn_rng_seed(struct rvn_rng *r, uint64_t seed);
uint64_t rvn_rng_next(struct rvn_rng *r);
/* Unbiased uniform in [0, bound): rejection below the largest multiple of
 * bound that fits 2^32, drawn from the top half of a 64-bit output. A
 * bound of 0 is a caller bug and returns 0 instead of dividing by zero. */
uint32_t rvn_rng_below(struct rvn_rng *r, uint32_t bound);

#endif /* RVN_CORE_H */
