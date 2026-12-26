#define _POSIX_C_SOURCE 200809L
/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/mp.h"
#include "core/core.h"
#include "sim/walkmap.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static pthread_mutex_t mp_dir_lock = PTHREAD_MUTEX_INITIALIZER;

static inline uint8_t fold_ascii(uint8_t c)
{ return c >= 'A' && c <= 'Z' ? (uint8_t)(c + ('a' - 'A')) : c; }
static int mp_eq_ci(const char *a, const char *b)
{
  while (*a && fold_ascii((uint8_t)*a) == fold_ascii((uint8_t)*b)) { ++a; ++b; }
  return fold_ascii((uint8_t)*a) == fold_ascii((uint8_t)*b);
}
struct mp_lex { const char *s; size_t len, pos; };
static void lex_skip(struct mp_lex *lx)
{
  while (lx->pos < lx->len) {
    if ((uint8_t)lx->s[lx->pos] <= ' ') { ++lx->pos; continue; }
    if (lx->s[lx->pos] != '#' && !(lx->len - lx->pos > 1 &&
        lx->s[lx->pos] == '/' && lx->s[lx->pos + 1] == '/')) break;
    while (lx->pos < lx->len && lx->s[lx->pos] != '\n') ++lx->pos;
  }
}
static int lex_ident(struct mp_lex *lx, char *dst, size_t cap)
{
  lex_skip(lx);
  size_t start = lx->pos;
  while (lx->pos < lx->len) {
    uint8_t c = fold_ascii((uint8_t)lx->s[lx->pos]);
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
          c == '_' || c == '.' || c == '+' || c == '-')) break;
    ++lx->pos;
  }
  size_t n = lx->pos - start;
  if (!n || n >= cap) return -1;
  memcpy(dst, lx->s + start, n); dst[n] = '\0'; return 0;
}
static int lex_quoted(struct mp_lex *lx, char *dst, size_t cap)
{
  size_t n = 0;
  for (;;) {
    lex_skip(lx);
    if (lx->pos == lx->len || lx->s[lx->pos++] != '"' || !cap) return -1;
    while (lx->pos < lx->len && lx->s[lx->pos] != '"') {
      char c = lx->s[lx->pos++];
      if (c == '\\') {
        if (lx->pos == lx->len) return -1;
        c = lx->s[lx->pos++];
        switch (c) { case 'n': c = '\n'; break; case 'r': c = '\r'; break; case 't': c = '\t'; break; case '"': case '\\': break; default: return -1; }
      }
      if (!c || n == cap - 1) return -1;
      dst[n++] = c;
    }
    if (lx->pos == lx->len) return -1;
    ++lx->pos; dst[n] = '\0';
    while (lx->pos < lx->len && memchr(" \t\r", lx->s[lx->pos], 3)) ++lx->pos;
    if (lx->pos == lx->len || lx->s[lx->pos] != '\\') return 0;
    do { ++lx->pos; } while (lx->pos < lx->len && memchr(" \t\r", lx->s[lx->pos], 3));
    if (lx->pos == lx->len || lx->s[lx->pos++] != '\n') return -1;
  }
}
static int lex_i32(struct mp_lex *lx, int32_t *out) { char s[64], *end; if (lex_ident(lx, s, sizeof s)) return -1; errno = 0; long v = strtol(s, &end, 0); if (errno || *end || v < INT32_MIN || v > INT32_MAX) return -1; *out = (int32_t)v; return 0; }
static int lex_u32(struct mp_lex *lx, uint32_t *out) { char s[64], *end; if (lex_ident(lx, s, sizeof s) || s[0] == '-') return -1; errno = 0; unsigned long v = strtoul(s, &end, 0); if (errno || *end || v > UINT32_MAX) return -1; *out = (uint32_t)v; return 0; }
void rvn_mp_module_init(struct rvn_mp_module *m)
{
  memset(m, 0, sizeof *m);
  m->defaults.max_players = RVN_MP_SEATS;
  m->defaults.admit_new = 1;
}

struct mp_kw { const char *name; uint32_t mask; };
static int parse_kw(struct mp_lex *lx, const struct mp_kw *tbl, size_t count, uint32_t *out)
{
  char key[64];
  if (lex_ident(lx, key, sizeof key)) return -1;
  for (size_t i = 0; i < count; ++i)
    if (mp_eq_ci(key, tbl[i].name)) { *out = tbl[i].mask; return 0; }
  return -1;
}
static int take(struct mp_lex *lx, char c)
{
  lex_skip(lx);
  if (lx->pos == lx->len || lx->s[lx->pos] != c) return 0;
  ++lx->pos;
  return 1;
}
static int expect(struct mp_lex *lx, const char *key)
{
  char word[64];
  return !lex_ident(lx, word, sizeof word) && mp_eq_ci(word, key);
}
static int parse_flag_expr(struct mp_lex *lx, const struct mp_kw *tbl, size_t count, uint32_t *out)
{
  uint32_t flags = 0, bit;
  do {
    if (parse_kw(lx, tbl, count, &bit)) return -1;
    flags |= bit;
  } while (take(lx, '|'));
  *out = flags;
  return 0;
}
#define COUNT(a) (sizeof (a) / sizeof *(a))
static const struct mp_kw mod_flags[] = {
  {"GAMEMOD_SINGLEPLAYER", RVN_MP_MOD_SINGLEPLAYER},
  {"GAMEMOD_MULTIPLAYER", RVN_MP_MOD_MULTIPLAYER},
  {"GAMEMOD_DEATHMATCH", RVN_MP_MOD_DEATHMATCH},
  {"GAMEMOD_MUD", RVN_MP_MOD_MUD},
  {"GAMEMOD_ZIPFILE", RVN_MP_MOD_ZIPFILE},
  {"GAMEMOD_ISDEMO", RVN_MP_MOD_ISDEMO},
  {"GAMEMOD_SELFRUNNING", RVN_MP_MOD_SELFRUNNING}
};
static const struct mp_kw session_flags[] = {
  {"SESOPT_FLAGS_EDITSTATS", RVN_MP_SESOPT_EDITSTATS},
  {"SESOPT_FLAGS_EDITEQUIP", RVN_MP_SESOPT_EDITEQUIP},
  {"SESOPT_FLAGS_LOOTCORPSES", RVN_MP_SESOPT_LOOTCORPSES},
  {"SESOPT_FLAGS_NOMONSTERS", RVN_MP_SESOPT_NOMONSTERS},
  {"SESOPT_FLAGS_PASSREQUIRED", RVN_MP_SESOPT_PASSREQUIRED}
};
#define OPT(group, suffix, value) { "SESOPT_" #group "_" #suffix, RVN_MP_##value }
static const struct mp_kw viewing[] = {
  OPT(VIEWING, NONE, VIEW_NONE), OPT(VIEWING, ALL, VIEW_ALL),
  OPT(VIEWING, SELECTABLE, VIEW_SELECTABLE)
};
static const struct mp_kw pking[] = {
  OPT(PKING, NONE, PK_NONE), OPT(PKING, ALL, PK_ALL), OPT(PKING, SELECTABLE, PK_SELECTABLE)
};
static const struct mp_kw access_kws[] = {
  OPT(ACCESS, OPEN, ACCESS_OPEN), OPT(ACCESS, NEWPLAYER, ACCESS_NEWPLAYER),
  OPT(ACCESS, GUEST, ACCESS_GUEST), OPT(ACCESS, VALIDATE, ACCESS_VALIDATE)
};
static const struct mp_kw respenalty[] = {
  OPT(RESPENALTY, NONE, RES_NONE), OPT(RESPENALTY, ATPARTY, RES_ATPARTY),
  OPT(RESPENALTY, ALL, RES_ALL)
};
#undef OPT

static int parse_startpos(struct mp_lex *lx, struct rvn_mp_module *m)
{
  if (m->startpos_count == RVN_MP_MAX_STARTPOS) return -1;
  struct rvn_mp_startpos *p = &m->startpos[m->startpos_count];
  if (lex_quoted(lx, p->name, sizeof p->name) || !expect(lx, "LEVEL") ||
      lex_i32(lx, &p->level) || !expect(lx, "POINTS")) return -1;
  if (!take(lx, '(')) return -1;
  for (;;) {
    if (p->point_count == RVN_MP_MAX_START_PTS) return -1;
    struct rvn_mp_point *pt = &p->points[p->point_count++];
    if (lex_i32(lx, &pt->x) || !take(lx, ',') ||
        lex_i32(lx, &pt->y) || !take(lx, ',') || lex_i32(lx, &pt->z) ||
        !take(lx, ')')) return -1;
    (void)take(lx, ',');
    if (!take(lx, '(')) break;
  }
  ++m->startpos_count;
  return 0;
}

int rvn_mp_module_parse_mem(const uint8_t *buf, size_t len, struct rvn_mp_module *out)
{
  if (!out || !buf || !len || len > 1048576u) return -1;
  struct mp_lex lx = { (const char *)buf, len, 0 };
  struct rvn_mp_module tmp;
  rvn_mp_module_init(&tmp);
  if (!expect(&lx, "MODULE") || lex_quoted(&lx, tmp.dir_name, sizeof tmp.dir_name) ||
      !tmp.dir_name[0] || !expect(&lx, "BEGIN")) return -1;
  char key[64], ignored[RVN_MP_MAX_DESC];
  uint32_t val;
  struct rvn_mp_opts *o = &tmp.defaults;
  while (!lex_ident(&lx, key, sizeof key)) {
    if (mp_eq_ci(key, "END")) { *out = tmp; return 0; }
    int rc;
#define FIELD(name, field, parse) if (mp_eq_ci(key, name)) rc = parse(&lx, &field)
#define STR(name, field) if (mp_eq_ci(key, name)) rc = lex_quoted(&lx, field, sizeof field)
#define ENUM(name, field, tbl, type) if (mp_eq_ci(key, name)) { \
      rc = parse_kw(&lx, tbl, COUNT(tbl), &val); if (!rc) field = (enum type)val; }
    STR("NAME", tmp.display_name);
    else if (mp_eq_ci(key, "DESC") || mp_eq_ci(key, "DESCRIPTION"))
      rc = lex_quoted(&lx, tmp.desc, sizeof tmp.desc);
    else STR("GAMENAME", o->game_name);
    else STR("HOSTNAME", o->host_name);
    else FIELD("UNIQUEID", tmp.unique_id, lex_u32);
    else FIELD("MINHOURS", tmp.min_hours, lex_u32);
    else FIELD("MAXHOURS", tmp.max_hours, lex_u32);
    else FIELD("MINLEVEL", o->min_level, lex_u32);
    else FIELD("MAXLEVEL", o->max_level, lex_u32);
    else if (mp_eq_ci(key, "MAXPLAYERS")) {
      if (lex_u32(&lx, &o->max_players) || o->max_players < 1u ||
          o->max_players > 256u) return -1;
      rc = 0;
    } else FIELD("MAXONLINE", o->max_online, lex_u32);
    else if (mp_eq_ci(key, "FLAGS"))
      rc = parse_flag_expr(&lx, mod_flags, COUNT(mod_flags), &tmp.flags);
    else if (mp_eq_ci(key, "SESSIONFLAGS"))
      rc = parse_flag_expr(&lx, session_flags, COUNT(session_flags), &o->session_flags);
    else ENUM("VIEWING", o->viewing, viewing, rvn_mp_viewing)
    else ENUM("PKING", o->pking, pking, rvn_mp_pking)
    else ENUM("ACCESS", o->access, access_kws, rvn_mp_access)
    else if (mp_eq_ci(key, "RESPENALTY")) {
      if (parse_kw(&lx, respenalty, COUNT(respenalty), &val)) return -1;
      o->res_penalty = (enum rvn_mp_respenalty)val;
      struct mp_lex peek = lx;
      if (expect(&peek, "PENALTY")) {
        if (lex_u32(&peek, &o->exp_penalty_pct) || o->exp_penalty_pct > 100u) return -1;
        lx = peek;
      }
      rc = 0;
    } else if (mp_eq_ci(key, "ADMITNEW")) {
      if (lex_u32(&lx, &val) || val > 1u) return -1;
      o->admit_new = (uint8_t)val;
      rc = 0;
    } else FIELD("STARTPOSIDX", o->startpos_idx, lex_u32);
    else if (mp_eq_ci(key, "STARTPOS")) rc = parse_startpos(&lx, &tmp);
    else if (mp_eq_ci(key, "VERSION") || mp_eq_ci(key, "GAMEVERSION"))
      rc = lex_ident(&lx, ignored, sizeof ignored);
    else STR("MUDIP", ignored);
    else return -1;
#undef ENUM
#undef STR
#undef FIELD
    if (rc) return -1;
  }
  return -1;
}
#undef COUNT

int rvn_mp_module_load_vfs(const struct rvn_vfs *vfs, const char *path, struct rvn_mp_module *out)
{
  uint8_t *buf = NULL;
  size_t len = 0;
  if (!vfs || !path || !out ||
      rvn_vfs_read(vfs, path, 1048576u, &buf, &len) != RVN_VFS_OK) return -1;
  int rc = rvn_mp_module_parse_mem(buf, len, out);
  free(buf);
  return rc;
}

uint64_t rvn_mp_module_hash(const struct rvn_mp_module *m)
{
  if (!m) return 0;
  struct rvn_hash hs;
  const struct rvn_mp_opts *o = &m->defaults;
  rvn_hash_init(&hs);
  rvn_hash_bytes(&hs, m->dir_name, sizeof m->dir_name);
  rvn_hash_bytes(&hs, m->display_name, sizeof m->display_name);
  rvn_hash_bytes(&hs, m->desc, sizeof m->desc);
  rvn_hash_u32(&hs, m->unique_id);
  rvn_hash_u32(&hs, m->flags);
  rvn_hash_bytes(&hs, o->game_name, sizeof o->game_name);
  rvn_hash_bytes(&hs, o->host_name, sizeof o->host_name);
  rvn_hash_u32(&hs, o->session_flags);
  rvn_hash_u32(&hs, (uint32_t)o->viewing);
  rvn_hash_u32(&hs, (uint32_t)o->pking);
  rvn_hash_u32(&hs, (uint32_t)o->access);
  rvn_hash_u32(&hs, (uint32_t)o->res_penalty);
  rvn_hash_u32(&hs, o->exp_penalty_pct);
  rvn_hash_u32(&hs, o->min_level);
  rvn_hash_u32(&hs, o->max_level);
  rvn_hash_u32(&hs, o->max_players);
  rvn_hash_u32(&hs, o->max_online);
  rvn_hash_u32(&hs, o->admit_new);
  rvn_hash_u32(&hs, o->startpos_idx);
  rvn_hash_u64(&hs, o->join_key_hash);
  rvn_hash_u32(&hs, m->min_hours);
  rvn_hash_u32(&hs, m->max_hours);
  rvn_hash_u32(&hs, m->startpos_count);
  for (uint32_t i = 0; i < m->startpos_count && i < RVN_MP_MAX_STARTPOS; ++i) {
    const struct rvn_mp_startpos *p = &m->startpos[i];
    rvn_hash_bytes(&hs, p->name, sizeof p->name);
    rvn_hash_u32(&hs, (uint32_t)p->level);
    rvn_hash_u32(&hs, p->point_count);
    for (uint32_t j = 0; j < p->point_count && j < RVN_MP_MAX_START_PTS; ++j) {
      rvn_hash_u32(&hs, (uint32_t)p->points[j].x);
      rvn_hash_u32(&hs, (uint32_t)p->points[j].y);
      rvn_hash_u32(&hs, (uint32_t)p->points[j].z);
    }
  }
  return rvn_hash_digest(&hs);
}

uint64_t rvn_mp_hash_join_key(const char *key)
{
  if (!key || !*key) return 0;
  struct rvn_hash hs;
  rvn_hash_init(&hs);
  rvn_hash_bytes(&hs, key, strlen(key));
  uint64_t digest = rvn_hash_digest(&hs);
  return digest == 0 ? 1u : digest;
}

static void bounded_copy(char *dst, size_t cap, const char *src)
{
  if (!cap) return;
  size_t len = 0;
  while (len + 1u < cap && src[len] != '\0') ++len;
  if (len) memcpy(dst, src, len);
  dst[len] = '\0';
}

void rvn_mp_char_defaults(struct rvn_mp_char *c, const char *name, const char *archetype)
{
  if (!c) return;
  struct rvn_mp_char fresh = {
    .level = 1, .gold = 100, .strn = 10, .cons = 10, .agil = 10,
    .rflx = 10, .mind = 10, .luck = 10, .view_opt_in = 1, .host_validated = 0
  };
  bounded_copy(fresh.name, sizeof fresh.name, name ? name : "");
  bounded_copy(fresh.archetype, sizeof fresh.archetype,
               archetype && *archetype ? archetype : "Warrior");
  *c = fresh;
}

static uint16_t chr_u16(const uint8_t *p)
{
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t chr_u32(const uint8_t *p)
{
  return (uint32_t)chr_u16(p) | ((uint32_t)chr_u16(p + 2) << 16);
}

static int32_t chr_i32(const uint8_t *p)
{
  uint32_t value = chr_u32(p);
  return value <= INT32_MAX ? (int32_t)value : -1 - (int32_t)(UINT32_MAX - value);
}

static void chr_decode_tag(const uint8_t *p, uint8_t tag[4])
{
  for (size_t i = 0; i < 4u; ++i)
    tag[i] = p[i] ^ 0x80u;
}

int rvn_mp_char_from_chr(struct rvn_mp_char *out, const struct rvn_chr *chr)
{
  if (!out || !chr || !chr->name[0]) return -1;
  const char *archetype;
  switch (chr->hdr_u16[2]) {
    case 0x81u: archetype = "Bayne"; break;
    case 0x82u: archetype = "Morganna"; break;
    case 0x83u: archetype = "Locke"; break;
    case 0x84u: archetype = "Navarro"; break;
    default: archetype = "Player"; break;
  }
  rvn_mp_char_defaults(out, chr->name, archetype);
  out->gold = 0;
  out->has_equipment = 0;

  const uint8_t *tail = chr->tail;
  if (tail && chr->tail_len >= 37u) {
    uint8_t sc = tail[36];
    size_t items_pos = 37u + (size_t)sc * 8u;
    if (items_pos <= chr->tail_len) {
      static const char stat_tags[][4] = {"STRN", "CONS", "AGIL", "RFLX", "MIND", "LUCK"};
      int32_t *stats[] = {&out->strn, &out->cons, &out->agil, &out->rflx, &out->mind, &out->luck};
      for (size_t pos = 37u; pos < items_pos; pos += 8u) {
        int32_t val = chr_i32(tail + pos);
        uint8_t tag[4];
        chr_decode_tag(tail + pos + 4u, tag);
        if (memcmp(tag, "LEV", sizeof tag) == 0) {
          if (val >= 1 && val <= 100) out->level = (uint32_t)val;
        } else if (memcmp(tag, "EXP", sizeof tag) == 0) {
          if (val >= 0) out->exp = (uint32_t)val;
        } else if (memcmp(tag, "HLT", sizeof tag) == 0) {
          if (val > 0) out->base_hp = val;
        } else if (memcmp(tag, "MAN", sizeof tag) == 0) {
          if (val > 0) out->base_mana = val;
        } else if (memcmp(tag, "FAT", sizeof tag) == 0) {
          if (val > 0) out->base_stamina = val;
        } else if (val >= 1 && val <= 100) {
          for (size_t i = 0; i < sizeof stats / sizeof stats[0]; ++i) {
            if (memcmp(tag, stat_tags[i], sizeof tag) == 0) {
              *stats[i] = val;
              break;
            }
          }
        }
      }

      static const uint8_t item_sig[] = {0xc0u, 0x04u, 0x40u, 0x00u};
      size_t pos = items_pos;
      while (chr->tail_len - pos >= 62u) {
        const uint8_t *item = tail + pos;
        if (memcmp(item + 12u, item_sig, sizeof item_sig) != 0) {
          ++pos;
          continue;
        }
        uint16_t class_id = chr_u16(item);
        uint32_t type_id = chr_u32(item + 2u);
        uint8_t isc = item[61];
        size_t item_size = 62u + (size_t)isc * 8u;
        if (item_size > chr->tail_len - pos) break;

        uint32_t amount = 1u;
        for (size_t off = 62u; off < item_size; off += 8u) {
          uint8_t tag[4];
          chr_decode_tag(item + off + 4u, tag);
          if (memcmp(tag, "AMT", sizeof tag) == 0) {
            int32_t val = chr_i32(item + off);
            amount = val > 0 ? (uint32_t)val : 1u;
          }
        }
        if (class_id == 8u) {
          out->gold = amount > UINT32_MAX - out->gold ? UINT32_MAX : out->gold + amount;
        } else {
          if (out->item_count < RVN_MP_MAX_ITEMS)
            out->items[out->item_count++] = (struct rvn_mp_item){class_id, type_id, amount};
          if (class_id == 1u || class_id == 2u || class_id == 19u)
            out->has_equipment = 1u;
        }
        pos += item_size;
      }
    }
  }

  out->chr_source_hash = rvn_chr_hash(chr);
  return 0;
}

static int char_fields_valid(const struct rvn_mp_char *c);
static int32_t calc_char_hp(const struct rvn_mp_char *c);

static int mp_chr_write_stat(struct rvn_chr *chr, const char *tag, int32_t value)
{
  if (rvn_chr_set_stat(chr, tag, value)) return 1;
  if (!chr || !chr->tail || chr->tail_len < 37u || chr->tail[36] == UINT8_MAX) return 0;
  if (rvn_chr_stat_count(chr) != chr->tail[36]) return 0;
  uint8_t entry[8];
  uint32_t bits = (uint32_t)value;
  for (size_t i = 0; i < 4u; ++i) entry[i] = (uint8_t)(bits >> (8u * i));
  size_t tag_len = strlen(tag);
  for (size_t i = 0; i < 4u; ++i)
    entry[4u + i] = (uint8_t)((i < tag_len ? (uint8_t)tag[i] : 0u) ^ 0x80u);
  size_t off = 37u + 8u * (size_t)chr->tail[36];
  if (!rvn_chr_set_tail_bytes(chr, off, 0, entry, sizeof entry)) return 0;
  ++chr->tail[36];
  return 1;
}

enum { MP_RECORD_CAP = 512, MP_TREE_DEPTH = 64 };
struct mp_record { size_t off, len, count_off, subtree_end; };
struct mp_region { struct mp_record records[MP_RECORD_CAP]; size_t count, start, end; int framed; };

static int mp_item_header(const uint8_t *item, size_t avail)
{
  static const uint8_t sig[4] = {0xc0, 0x04, 0x40, 0x00};
  static const uint8_t ff4[4] = {0xff, 0xff, 0xff, 0xff};
  static const uint8_t zeros[12] = {0};
  if (avail < 62u) return 0;
  uint16_t cls = chr_u16(item);
  return cls >= 1u && cls <= 32u && !memcmp(item + 12u, sig, 4u) &&
    !memcmp(item + 45u, ff4, 4u) && !memcmp(item + 16u, zeros, 12u) &&
    !memcmp(item + 59u, zeros, 2u);
}

static int has_item_signature(const uint8_t *tail, size_t from, size_t to)
{
  for (size_t p = from; to - p >= 62u; ++p)
    if (mp_item_header(tail + p, to - p)) return 1;
  return 0;
}

static size_t mp_item_len(const uint8_t *item, size_t avail)
{
  if (!mp_item_header(item, avail)) return 0;
  size_t len = 62u + (size_t)item[61] * 8u;
  if (len > avail) return 0;
  for (size_t i = 0; i < item[61]; ++i) {
    int padded = 0;
    for (size_t j = 0; j < 4u; ++j) {
      unsigned ch = item[62u + i * 8u + 4u + j] ^ 0x80u;
      if (!ch) { if (!j) return 0; padded = 1; }
      else if (padded || !((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'))) return 0;
    }
  }
  return len;
}

static int parse_mp_tree(const uint8_t *tail, size_t end, size_t *cur,
                         struct mp_region *region, unsigned depth)
{
  if (depth >= MP_TREE_DEPTH || *cur > end || end - *cur < 4u) return 0;
  size_t count_off = *cur;
  uint32_t count = chr_u32(tail + *cur);
  *cur += 4u;
  if (count > 256u) return 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (*cur > end || end - *cur < 2u || tail[*cur] || tail[*cur + 1u] ||
        region->count == MP_RECORD_CAP) return 0;
    *cur += 2u;
    size_t len = mp_item_len(tail + *cur, end - *cur);
    if (!len) return 0;
    size_t index = region->count++;
    region->records[index] = (struct mp_record){*cur, len, count_off, 0};
    *cur += len;
    if (*cur < end && !(end - *cur >= 2u && !tail[*cur] && !tail[*cur + 1u] &&
                        mp_item_len(tail + *cur + 2u, end - *cur - 2u)) &&
        !parse_mp_tree(tail, end, cur, region, depth + 1u)) return 0;
    region->records[index].subtree_end = *cur;
  }
  return 1;
}

static int find_mp_item_region(const uint8_t *tail, size_t start, size_t end,
                               struct mp_region *region)
{
  memset(region, 0, sizeof *region);
  region->start = end;
  region->end = end;
  size_t cur = start;
  while (cur < end && region->count < MP_RECORD_CAP) {
    size_t len = mp_item_len(tail + cur, end - cur);
    if (!len) break;
    region->records[region->count++] = (struct mp_record){cur, len, 0, cur + len};
    cur += len;
  }
  if (region->count && !has_item_signature(tail, cur, end)) {
    region->start = start; region->end = cur; region->framed = 0; return 0;
  }
  if (end - start >= 4u) {
    for (size_t p = start; p <= end - 4u; ++p) {
      region->count = 0;
      cur = p;
      if (parse_mp_tree(tail, end, &cur, region, 0) && cur == end && region->count) {
        if (has_item_signature(tail, start, p)) { region->count = 0; return -1; }
        region->start = p; region->framed = 1; return 0;
      }
    }
  }
  region->count = 0;
  if (has_item_signature(tail, start, end)) return -1;
  return 0;
}

static void mp_write_u32(uint8_t *p, uint32_t value)
{
  for (unsigned i = 0; i < 4u; ++i) p[i] = (uint8_t)(value >> (8u * i));
}

int rvn_mp_char_to_chr(const struct rvn_mp_char *in, const struct rvn_chr *template_opt,
                       struct rvn_chr *out)
{
  if (!in || !out || !in->name[0] || !char_fields_valid(in)) return -1;
  struct rvn_chr tmp;
  rvn_chr_init(&tmp);
  uint16_t archetype = 0x83u;
  int known_archetype = 1;
  if (mp_eq_ci(in->archetype, "Bayne")) archetype = 0x81u;
  else if (mp_eq_ci(in->archetype, "Morganna")) archetype = 0x82u;
  else if (mp_eq_ci(in->archetype, "Navarro")) archetype = 0x84u;
  else if (!mp_eq_ci(in->archetype, "Locke")) known_archetype = 0;
  if ((template_opt ? rvn_chr_clone(template_opt, &tmp) :
       rvn_chr_build_default(&tmp, in->name, archetype)) != RVN_SAVE_OK ||
      !rvn_chr_set_name(&tmp, in->name)) goto fail;
  if (known_archetype) tmp.hdr_u16[2] = archetype;
  const struct { const char *tag; int32_t value; } stats[] = {
    {"LEV", (int32_t)in->level},
    {"EXP", in->exp > INT32_MAX ? INT32_MAX : (int32_t)in->exp},
    {"HLT", in->base_hp > 0 ? in->base_hp : calc_char_hp(in)},
    {"MAN", in->base_mana > 0 ? in->base_mana : 25},
    {"FAT", in->base_stamina > 0 ? in->base_stamina : 75},
    {"STRN", in->strn}, {"CONS", in->cons}, {"AGIL", in->agil},
    {"RFLX", in->rflx}, {"MIND", in->mind}, {"LUCK", in->luck}
  };
  for (size_t i = 0; i < sizeof stats / sizeof stats[0]; ++i)
    if (!mp_chr_write_stat(&tmp, stats[i].tag, stats[i].value)) goto fail;

  if (tmp.tail && tmp.tail_len >= 37u) {
    size_t pos = 37u + (size_t)tmp.tail[36] * 8u;
    if (pos <= tmp.tail_len) {
      static const uint8_t sig[] = {0xc0u, 0x04u, 0x40u, 0x00u};
      uint32_t remaining = in->gold;
      if (!mp_item_len(tmp.tail + pos, tmp.tail_len - pos) &&
          tmp.tail_len - pos >= 2u && tmp.tail[pos] == 1u && tmp.tail[pos + 1u] > 0u &&
          2u + tmp.tail[pos + 1u] <= tmp.tail_len - pos)
        pos += 2u + tmp.tail[pos + 1u];
      struct mp_region region;
      if (find_mp_item_region(tmp.tail, pos, tmp.tail_len, &region) != 0) goto fail;
      uint32_t tmpl_gold = 0;
      int has_gold_rec = 0;
      for (size_t r = 0; r < region.count; ++r) {
        const struct mp_record *record = &region.records[r];
        const uint8_t *item = tmp.tail + record->off;
        if (chr_u16(item) != 8u) continue;
        const uint8_t *amount = NULL;
        for (size_t off = 62u; off < record->len; off += 8u) {
          uint8_t tag[4];
          chr_decode_tag(item + off + 4u, tag);
          if (memcmp(tag, "AMT", sizeof tag) == 0) amount = item + off;
        }
        uint32_t value = amount ? chr_u32(amount) : 1u;
        tmpl_gold = value > UINT32_MAX - tmpl_gold ? UINT32_MAX : tmpl_gold + value;
        has_gold_rec = 1;
      }
      int preserve_gold = has_gold_rec && tmpl_gold == remaining;
      if (preserve_gold) remaining = 0;
      size_t emitted = 0;
      for (size_t r = 0; r < region.count; ++r) {
        struct mp_record *record = &region.records[r];
        pos = record->off;
        size_t size = record->len;
        uint8_t *item = tmp.tail + pos;
        if (chr_u16(item) != 8u) { if (++emitted > 512u) goto fail; continue; }
        if (preserve_gold) { if (++emitted > 512u) goto fail; continue; }
        size_t amount_off = 0;
        for (size_t off = 62u; off < size; off += 8u) {
          uint8_t tag[4];
          chr_decode_tag(item + off + 4u, tag);
          if (memcmp(tag, "AMT", sizeof tag) == 0) amount_off = off;
        }
        if (!remaining) {
          size_t delete_off = pos - (region.framed ? 2u : 0u);
          size_t delete_end = pos + size;
          if (region.framed) {
            uint32_t count = chr_u32(tmp.tail + record->count_off);
            uint32_t child_count = 0;
            if (record->subtree_end > pos + size) {
              size_t child_count_off = delete_end;
              child_count = chr_u32(tmp.tail + child_count_off);
              delete_end += 4u;
              for (size_t d = r + 1u; d < region.count; ++d)
                if (region.records[d].count_off == child_count_off)
                  region.records[d].count_off = record->count_off;
            }
            if (!count || count - 1u > 256u || child_count > 256u - (count - 1u)) goto fail;
            mp_write_u32(tmp.tail + record->count_off, count - 1u + child_count);
          }
          size_t delete_len = delete_end - delete_off;
          if (!rvn_chr_set_tail_bytes(&tmp, delete_off, delete_len, NULL, 0)) goto fail;
          region.end -= delete_len;
          for (size_t j = r + 1u; j < region.count; ++j) {
            region.records[j].off -= delete_len;
            region.records[j].subtree_end -= delete_len;
            if (region.framed && region.records[j].count_off > delete_off)
              region.records[j].count_off -= delete_len;
          }
          continue;
        }
        uint32_t chunk = remaining > (uint32_t)INT32_MAX ? (uint32_t)INT32_MAX : remaining;
        if (amount_off) mp_write_u32(item + amount_off, chunk);
        else {
          uint8_t entry[8] = {0, 0, 0, 0, 'A' ^ 0x80, 'M' ^ 0x80, 'T' ^ 0x80, 0x80};
          if (item[61] == UINT8_MAX) goto fail;
          mp_write_u32(entry, chunk);
          if (!rvn_chr_set_tail_bytes(&tmp, pos + size, 0, entry, sizeof entry)) goto fail;
          region.end += sizeof entry;
          ++tmp.tail[pos + 61u];
          for (size_t j = r + 1u; j < region.count; ++j) {
            region.records[j].off += sizeof entry;
            region.records[j].subtree_end += sizeof entry;
            if (region.framed && region.records[j].count_off >= pos + size)
              region.records[j].count_off += sizeof entry;
          }
        }
        remaining -= chunk;
        if (++emitted > 512u) goto fail;
      }
      if (!region.count && !region.framed && remaining) {
        uint8_t count[4] = {0};
        region.start = tmp.tail_len;
        region.framed = 1;
        if (!rvn_chr_set_tail_bytes(&tmp, tmp.tail_len, 0, count, sizeof count)) goto fail;
        region.end = tmp.tail_len;
      }
      while (remaining > 0) {
        if (++emitted > 512u) goto fail;
        uint32_t chunk = remaining > (uint32_t)INT32_MAX ? (uint32_t)INT32_MAX : remaining;
        uint8_t money_rec[72] = {0};
        uint8_t *item = money_rec + 2u;
        item[0] = 8;
        memcpy(item + 12u, sig, sizeof sig);
        memset(item + 45u, 0xff, 4u);
        item[58] = 1; item[61] = 1;
        mp_write_u32(item + 62u, chunk);
        item[66] = 'A' ^ 0x80; item[67] = 'M' ^ 0x80;
        item[68] = 'T' ^ 0x80; item[69] = 0x80;
        if (region.framed) {
          uint32_t root_count = chr_u32(tmp.tail + region.start);
          if (root_count >= 256u) goto fail;
          mp_write_u32(tmp.tail + region.start, root_count + 1u);
        }
        size_t insert_len = region.framed ? sizeof money_rec : sizeof money_rec - 2u;
        if (!rvn_chr_set_tail_bytes(&tmp, region.end, 0,
                                    money_rec + (region.framed ? 0u : 2u),
                                    insert_len)) goto fail;
        region.end += insert_len;
        remaining -= chunk;
      }
      if (region.framed && emitted == 0 && region.end == region.start + 4u &&
          !rvn_chr_set_tail_bytes(&tmp, region.start, 4u, NULL, 0)) goto fail;
    }
  }
  rvn_chr_free(out);
  *out = tmp;
  return 0;
fail:
  rvn_chr_free(&tmp);
  return -1;
}
static int opts_fields_valid(const struct rvn_mp_opts *o, uint32_t max_players_cap);

static int mod_fields_valid(const struct rvn_mp_module *m)
{
  if (!m || m->dir_name[0] == '\0' ||
      !memchr(m->dir_name, '\0', sizeof m->dir_name) ||
      !memchr(m->display_name, '\0', sizeof m->display_name) ||
      !memchr(m->desc, '\0', sizeof m->desc) ||
      !opts_fields_valid(&m->defaults, 256u) ||
      m->startpos_count > RVN_MP_MAX_STARTPOS) return 0;
  for (size_t i = 0; i < (size_t)m->startpos_count; ++i) {
    if (!memchr(m->startpos[i].name, '\0', sizeof m->startpos[i].name) ||
        m->startpos[i].point_count > RVN_MP_MAX_START_PTS) return 0;
  }
  return 1;
}

int rvn_mp_session_init(struct rvn_mp_session *s, const struct rvn_mp_module *mod,
                        const struct rvn_mp_opts *opts_opt, uint64_t seed)
{
  if (!s || !mod_fields_valid(mod)) return -1;
  struct rvn_mp_session fresh = {
    .mod = *mod, .opts = opts_opt ? *opts_opt : mod->defaults,
    .coop = { .host = 0, .owner = RVN_SEAT_NONE }, .rng_seed = seed
  };
  if (!fresh.opts.max_players || fresh.opts.max_players > RVN_MP_SEATS)
    fresh.opts.max_players = RVN_MP_SEATS;
  if (!opts_fields_valid(&fresh.opts, RVN_MP_SEATS)) return -1;
  memset(fresh.seat_device, RVN_MP_DEV_NONE, sizeof fresh.seat_device);
  *s = fresh;
  return 0;
}

static int device_slot_available(const struct rvn_mp_session *s, uint8_t seat,
                                 uint8_t device_id)
{
  uint32_t online = device_id != RVN_MP_DEV_NONE;
  for (uint8_t i = 0; i < RVN_MP_SEATS; ++i) {
    if (i == seat || !s->seat_ready[i]) continue;
    if (device_id != RVN_MP_DEV_NONE && s->seat_device[i] == device_id) return 0;
    if (s->seat_device[i] != RVN_MP_DEV_NONE) ++online;
  }
  return !s->opts.max_online || online <= s->opts.max_online;
}

static int validate_seat_admission(const struct rvn_mp_session *s, uint8_t seat,
                                    const struct rvn_mp_char *ch, uint8_t device_id)
{
  if (!ch || !ch->name[0] || !char_fields_valid(ch) ||
      device_id == RVN_MP_DEV_NONE) return -1;
  const struct rvn_mp_opts *o = &s->opts;
  if (((o->session_flags & RVN_MP_SESOPT_PASSREQUIRED) &&
       (!o->join_key_hash || ch->join_key_hash != o->join_key_hash)) ||
      (o->min_level && ch->level < o->min_level) ||
      (o->max_level && ch->level > o->max_level) ||
      (o->access == RVN_MP_ACCESS_NEWPLAYER && (ch->level != 1 || ch->has_equipment)) ||
      (o->access == RVN_MP_ACCESS_GUEST && ch->level != 1u && !ch->host_validated) ||
      (o->access == RVN_MP_ACCESS_VALIDATE && !ch->host_validated)) return -1;
  uint32_t count = 1;
  for (uint8_t i = 0; i < RVN_MP_SEATS; ++i) {
    if (i == seat || !s->seat_ready[i]) continue;
    ++count;
  }
  return count <= o->max_players && device_slot_available(s, seat, device_id) ? 0 : -1;
}

int rvn_mp_seat_assign(struct rvn_mp_session *s, uint8_t seat,
                       const struct rvn_mp_char *ch, uint8_t device_id)
{
  if (!s || s->coop.on || seat >= RVN_MP_SEATS ||
      validate_seat_admission(s, seat, ch, device_id)) return -1;
  s->chars[seat] = *ch;
  s->seat_device[seat] = device_id;
  s->seat_ready[seat] = 1;
  return 0;
}

int rvn_mp_seat_set_device(struct rvn_mp_session *s, uint8_t seat, uint8_t device_id)
{
  if (!s || seat >= RVN_MP_SEATS || !s->seat_ready[seat]) return -1;
  if (device_id != RVN_MP_DEV_NONE && !device_slot_available(s, seat, device_id)) return -1;
  s->seat_device[seat] = device_id;
  if (s->coop.seats[seat].active) s->coop.seats[seat].connected = device_id != RVN_MP_DEV_NONE;
  if (s->coop.on) rvn_coop_world_policy(&s->coop);
  return 0;
}

static int seat_actor_connected(const struct rvn_mp_session *s, uint8_t seat)
{
  return seat < RVN_MP_SEATS && s->seat_ready[seat] &&
         s->seat_device[seat] != RVN_MP_DEV_NONE &&
         (!s->coop.on || !s->coop.seats[seat].active || s->coop.seats[seat].connected);
}

int rvn_mp_seat_edit_stats(struct rvn_mp_session *s, uint8_t actor_seat,
                           uint8_t target_seat, int32_t strn, int32_t cons,
                           int32_t agil, int32_t rflx, int32_t mind, int32_t luck)
{
  if (!s || !seat_actor_connected(s, actor_seat) || actor_seat != s->coop.host ||
      target_seat >= RVN_MP_SEATS || !s->seat_ready[target_seat] ||
      !(s->opts.session_flags & RVN_MP_SESOPT_EDITSTATS)) return -1;
  const int32_t stats[] = { strn, cons, agil, rflx, mind, luck };
  for (size_t i = 0; i < sizeof stats / sizeof stats[0]; ++i)
    if (stats[i] < 1 || stats[i] > 100) return -1;
  struct rvn_mp_char *c = &s->chars[target_seat];
  c->strn = strn; c->cons = cons; c->agil = agil;
  c->rflx = rflx; c->mind = mind; c->luck = luck;
  return 0;
}

int rvn_mp_seat_set_equipment(struct rvn_mp_session *s, uint8_t actor_seat,
                              uint8_t target_seat, uint8_t has_equipment)
{
  if (!s || !seat_actor_connected(s, actor_seat) || actor_seat != s->coop.host ||
      target_seat >= RVN_MP_SEATS || !s->seat_ready[target_seat] ||
      !(s->opts.session_flags & RVN_MP_SESOPT_EDITEQUIP) || has_equipment > 1u)
    return -1;
  s->chars[target_seat].has_equipment = has_equipment;
  return 0;
}

int rvn_mp_monsters_enabled(const struct rvn_mp_session *s)
{
  return s != NULL && !(s->opts.session_flags & RVN_MP_SESOPT_NOMONSTERS);
}

int rvn_mp_can_view(const struct rvn_mp_session *s, uint8_t viewer_seat, uint8_t target_seat)
{
  if (!s || viewer_seat >= RVN_MP_SEATS || target_seat >= RVN_MP_SEATS ||
      !s->seat_ready[viewer_seat] || !s->seat_ready[target_seat]) return 0;
  if (viewer_seat == target_seat) return 1;
  return s->opts.viewing == RVN_MP_VIEW_ALL ||
         (s->opts.viewing == RVN_MP_VIEW_SELECTABLE && s->chars[target_seat].view_opt_in);
}

int rvn_mp_can_pk(const struct rvn_mp_session *s, uint8_t attacker_seat, uint8_t defender_seat)
{
  if (!s || attacker_seat >= RVN_MP_SEATS || defender_seat >= RVN_MP_SEATS ||
      attacker_seat == defender_seat) return 0;
  const struct rvn_coop_seat *a = &s->coop.seats[attacker_seat];
  const struct rvn_coop_seat *d = &s->coop.seats[defender_seat];
  if (!(s->coop.on ?
        (!s->coop.paused && a->active && a->connected && a->alive &&
         s->seat_device[attacker_seat] != RVN_MP_DEV_NONE && d->active && d->alive) :
        (s->seat_ready[attacker_seat] &&
         s->seat_device[attacker_seat] != RVN_MP_DEV_NONE &&
         s->seat_ready[defender_seat]))) return 0;
  return s->opts.pking == RVN_MP_PK_ALL ||
         (s->opts.pking == RVN_MP_PK_SELECTABLE &&
          s->chars[attacker_seat].pk_opt_in && s->chars[defender_seat].pk_opt_in);
}

static int32_t calc_char_hp(const struct rvn_mp_char *c)
{
  if (c->base_hp > 0) return c->base_hp;
  int64_t hp = 25 + ((int64_t)c->level - 1) * 10 +
               (c->cons > 0 ? (int64_t)c->cons * 2 : 0);
  if (hp < 25) return 25;
  if (hp > INT32_MAX) return INT32_MAX;
  return (int32_t)hp;
}

static void apply_char_resources(struct rvn_coop_seat *seat, const struct rvn_mp_char *ch)
{
  seat->hp = seat->max_hp = calc_char_hp(ch);
  seat->mana = seat->max_mana = ch->base_mana > 0 ? ch->base_mana : 25;
  seat->stamina = seat->max_stamina = ch->base_stamina > 0 ? ch->base_stamina : 75;
}

int rvn_mp_session_begin(struct rvn_mp_session *s, const struct rvn_walkmap *wm,
                         int32_t vw, int32_t vh)
{
  if (!s || !wm || s->coop.on || !mod_fields_valid(&s->mod) ||
      !opts_fields_valid(&s->opts, RVN_MP_SEATS)) return -1;
  uint8_t mask = 0;
  for (uint8_t i = 0; i < RVN_MP_SEATS; ++i)
    if (s->seat_ready[i]) mask |= 1u << i;
  if (!mask) return -1;

  int32_t level = 0;
  uint32_t point_count = 0;
  uint32_t idx = s->opts.startpos_idx;
  if (idx >= s->mod.startpos_count || idx >= RVN_MP_MAX_STARTPOS) idx = 0;
  if (s->mod.startpos_count) {
    level = s->mod.startpos[idx].level;
    point_count = s->mod.startpos[idx].point_count;
  }
  if (point_count > 0) {
    uint32_t p;
    for (p = 0; p < point_count && p < RVN_MP_MAX_START_PTS; ++p) {
      struct rvn_mp_point pt = s->mod.startpos[idx].points[p];
      if (rvn_coop_world_begin(&s->coop, wm, level, pt.x, pt.y, pt.z,
                               mask, vw, vh, 16, 24) == 0) break;
    }
    if (p == point_count || p == RVN_MP_MAX_START_PTS) return -1;
  } else {
    if (rvn_coop_world_begin(&s->coop, wm, level, 0, 0, 0,
                             mask, vw, vh, 16, 24) != 0) return -1;
  }
  for (uint8_t i = 0; i < RVN_MP_SEATS; ++i) {
    if (!s->seat_ready[i]) continue;
    const struct rvn_mp_char *ch = &s->chars[i];
    struct rvn_coop_seat *seat = &s->coop.seats[i];
    apply_char_resources(seat, ch);
    seat->connected = s->seat_device[i] != RVN_MP_DEV_NONE;
  }
  rvn_coop_world_policy(&s->coop);
  rvn_coop_world_solve_camera(&s->coop);
  s->active_level = level;
  s->tick = 0;
  return 0;
}

int rvn_mp_session_step(struct rvn_mp_session *s, const struct rvn_walkmap *wm,
                        const int32_t move_x[RVN_MP_SEATS],
                        const int32_t move_y[RVN_MP_SEATS], int32_t speed)
{
  if (!s || !s->coop.on || !wm || !move_x || !move_y || speed <= 0) return -1;
  rvn_coop_world_policy(&s->coop);
  for (uint8_t i = 0; i < RVN_MP_SEATS; ++i) {
    const struct rvn_coop_seat *seat = &s->coop.seats[i];
    if (seat->active && seat->connected && seat->alive && (move_x[i] || move_y[i]))
      rvn_coop_world_step_seat(&s->coop, wm, i, move_x[i], move_y[i], speed);
  }
  rvn_coop_world_solve_camera(&s->coop);
  ++s->tick;
  return 0;
}

static int within_reach(int32_t lv1, int32_t x1, int32_t y1, int32_t z1,
                        int32_t lv2, int32_t x2, int32_t y2, int32_t z2,
                        uint64_t max_dist)
{
  if (lv1 != lv2) return 0;
  const int64_t dx = (int64_t)x1 - x2;
  const int64_t dy = (int64_t)y1 - y2;
  const int64_t dz = (int64_t)z1 - z2;
  const uint64_t adx = (uint64_t)(dx < 0 ? -dx : dx);
  const uint64_t ady = (uint64_t)(dy < 0 ? -dy : dy);
  const uint64_t adz = (uint64_t)(dz < 0 ? -dz : dz);
  return adx <= max_dist && ady <= max_dist &&
         adx * adx + ady * ady <= max_dist * max_dist && adz <= 64u;
}

int rvn_mp_attack_seat(struct rvn_mp_session *s, uint8_t attacker_seat,
                       uint8_t defender_seat, int32_t dmg)
{
  if (!s || !s->coop.on || dmg <= 0 || !rvn_mp_can_pk(s, attacker_seat, defender_seat))
    return -1;
  const struct rvn_coop_seat *attacker = &s->coop.seats[attacker_seat];
  struct rvn_coop_seat *defender = &s->coop.seats[defender_seat];
  if (!within_reach(attacker->nav.level, attacker->nav.walker.x,
                    attacker->nav.walker.y, attacker->nav.walker.z,
                    defender->nav.level, defender->nav.walker.x,
                    defender->nav.walker.y, defender->nav.walker.z,
                    RVN_NAV_DEFAULT_TARGET_DIST)) return -1;
  if (dmg < defender->hp) {
    defender->hp -= dmg;
    return 0;
  }
  defender->hp = 0;
  defender->alive = 0;
  if (s->chars[attacker_seat].kills < UINT32_MAX) ++s->chars[attacker_seat].kills;
  struct rvn_mp_char *dead = &s->chars[defender_seat];
  if (dead->deaths < UINT32_MAX) ++dead->deaths;
  uint32_t drop = dead->gold / 4u;
  if (drop > UINT32_MAX - dead->corpse_gold) drop = UINT32_MAX - dead->corpse_gold;
  dead->gold -= drop;
  dead->corpse_gold += drop;
  dead->corpse_present = 1;
  dead->corpse_x = defender->nav.walker.x;
  dead->corpse_y = defender->nav.walker.y;
  dead->corpse_z = defender->nav.walker.z;
  dead->corpse_level = defender->nav.level;
  rvn_coop_world_policy(&s->coop);
  return 0;
}

int rvn_mp_loot_corpse(struct rvn_mp_session *s, uint8_t looter_seat,
                       uint8_t dead_seat)
{
  if (!s || !s->coop.on || !(s->opts.session_flags & RVN_MP_SESOPT_LOOTCORPSES) ||
      looter_seat >= RVN_MP_SEATS || dead_seat >= RVN_MP_SEATS) return -1;
  const struct rvn_coop_seat *looter = &s->coop.seats[looter_seat];
  struct rvn_mp_char *corpse = &s->chars[dead_seat];
  if (!looter->active || !looter->connected || !looter->alive || s->coop.paused ||
      s->seat_device[looter_seat] == RVN_MP_DEV_NONE || !s->seat_ready[dead_seat] ||
      !corpse->corpse_present) return -1;
  if (!within_reach(looter->nav.level, looter->nav.walker.x,
                    looter->nav.walker.y, looter->nav.walker.z,
                    corpse->corpse_level, corpse->corpse_x,
                    corpse->corpse_y, corpse->corpse_z,
                    RVN_NAV_DEFAULT_INTERACT_DIST)) return -1;
  if (corpse->corpse_gold > UINT32_MAX - s->chars[looter_seat].gold) return -1;
  corpse->corpse_x = 0;
  corpse->corpse_y = 0;
  corpse->corpse_z = 0;
  corpse->corpse_level = 0;
  s->chars[looter_seat].gold += corpse->corpse_gold;
  corpse->corpse_gold = 0;
  corpse->corpse_present = 0;
  return 0;
}

static int try_respawn_near(const struct rvn_mp_session *s, const struct rvn_walkmap *wm,
                            struct rvn_mp_point pos, int has_party,
                            struct rvn_nav_actor *cand)
{
  static const int32_t offsets[][2] = {
    {0, 0}, {-16, 0}, {16, 0}, {0, 16}, {0, -16}, {-16, 16},
    {16, -16}, {16, 16}, {-32, 0}, {32, 0}, {0, 32}, {0, -32}
  };
  for (size_t i = 0; i < sizeof offsets / sizeof offsets[0]; ++i) {
    int64_t tx = (int64_t)pos.x + offsets[i][0];
    int64_t ty = (int64_t)pos.y + offsets[i][1];
    if (tx < INT32_MIN || tx > INT32_MAX || ty < INT32_MIN || ty > INT32_MAX) continue;
    for (int snap = 1; snap >= 0; --snap) {
      if (rvn_nav_spawn(cand, wm, s->active_level, (int32_t)tx, (int32_t)ty, pos.z, snap) != 0)
        continue;
      if (!has_party || rvn_coop_world_in_view(&s->coop, s->coop.cam_x, s->coop.cam_y,
                                              cand->walker.x, cand->walker.y, cand->walker.z))
        return 1;
    }
  }
  return 0;
}

static uint8_t find_alive_anchor(const struct rvn_coop_world *coop)
{
  uint8_t owner = coop->owner;
  if (owner < RVN_MP_SEATS && coop->seats[owner].active && coop->seats[owner].alive)
    return owner;
  for (uint8_t i = 0; i < RVN_MP_SEATS; ++i)
    if (coop->seats[i].active && coop->seats[i].alive) return i;
  return RVN_SEAT_NONE;
}

static const struct rvn_mp_startpos *selected_startpos(const struct rvn_mp_session *s)
{
  if (!s || s->mod.startpos_count == 0) return NULL;
  uint32_t idx = (s->opts.startpos_idx < s->mod.startpos_count &&
                  s->opts.startpos_idx < RVN_MP_MAX_STARTPOS) ? s->opts.startpos_idx : 0u;
  return &s->mod.startpos[idx];
}

static int try_startpos_spawn(const struct rvn_mp_session *s,
                              const struct rvn_walkmap *wm, int has_party,
                              struct rvn_nav_actor *cand)
{
  const struct rvn_mp_startpos *start = selected_startpos(s);
  if (!start || start->level != s->active_level) return 0;
  for (uint32_t i = 0; i < start->point_count && i < RVN_MP_MAX_START_PTS; ++i) {
    if (try_respawn_near(s, wm, start->points[i], has_party, cand)) return 1;
  }
  return 0;
}

int rvn_mp_seat_admit(struct rvn_mp_session *s, const struct rvn_walkmap *wm,
                      uint8_t seat, const struct rvn_mp_char *ch, uint8_t device_id)
{
  if (!s || !s->coop.on || !wm || !s->opts.admit_new || seat >= RVN_MP_SEATS ||
      s->seat_ready[seat] || s->coop.seats[seat].active ||
      validate_seat_admission(s, seat, ch, device_id)) return -1;

  uint8_t anchor = find_alive_anchor(&s->coop);
  struct rvn_nav_actor cand;
  int found = 0;
  if (anchor < RVN_MP_SEATS) {
    const struct rvn_walker *walker = &s->coop.seats[anchor].nav.walker;
    struct rvn_mp_point pos = {walker->x, walker->y, walker->z};
    found = try_respawn_near(s, wm, pos, 1, &cand);
  } else {
    if (selected_startpos(s) != NULL)
      found = try_startpos_spawn(s, wm, 0, &cand);
    else
      found = try_respawn_near(s, wm, (struct rvn_mp_point){0}, 0, &cand);
  }
  if (!found) return -1;

  struct rvn_coop_world coop = s->coop;
  coop.seats[seat] = (struct rvn_coop_seat){
    .active = 1, .connected = 1, .alive = 1, .nav = cand
  };
  apply_char_resources(&coop.seats[seat], ch);
  rvn_coop_world_policy(&coop);
  if (rvn_coop_world_solve_camera(&coop)) return -1;

  s->chars[seat] = *ch;
  s->seat_device[seat] = device_id;
  s->seat_ready[seat] = 1;
  s->coop = coop;
  return 0;
}

int rvn_mp_respawn_seat(struct rvn_mp_session *s, const struct rvn_walkmap *wm,
                        uint8_t seat, enum rvn_mp_respawn_kind kind)
{
  if (!s || !s->coop.on || !wm || seat >= RVN_MP_SEATS) return -1;
  struct rvn_coop_seat *player = &s->coop.seats[seat];
  if (!player->active || !player->connected ||
      s->seat_device[seat] == RVN_MP_DEV_NONE || player->alive) return -1;

  const struct rvn_mp_startpos *start = selected_startpos(s);
  if (kind == RVN_MP_SPAWN_STARTPOS && start != NULL && start->level != s->active_level)
    return -1;

  uint8_t anchor = find_alive_anchor(&s->coop);
  int has_party = anchor < RVN_MP_SEATS;
  int used_party = 0;
  struct rvn_nav_actor cand;
  int found = 0;
  if ((kind == RVN_MP_SPAWN_STARTPOS || !has_party) && s->mod.startpos_count > 0)
    found = try_startpos_spawn(s, wm, has_party, &cand);
  if (!found && (has_party || s->mod.startpos_count == 0)) {
    const struct rvn_nav_actor *nav = has_party ? &s->coop.seats[anchor].nav : &player->nav;
    struct rvn_mp_point pos = {nav->walker.x, nav->walker.y, nav->walker.z};
    found = try_respawn_near(s, wm, pos, has_party, &cand);
    used_party = has_party && found;
  }
  if (!found) return -1;

  if (s->opts.res_penalty == RVN_MP_RES_ALL ||
      (s->opts.res_penalty == RVN_MP_RES_ATPARTY && used_party)) {
    uint32_t pct = s->opts.exp_penalty_pct;
    if (pct > 100u) pct = 100u;
    s->chars[seat].exp -= (uint32_t)((uint64_t)s->chars[seat].exp * pct / 100u);
  }
  player->nav = cand;
  player->alive = 1;
  player->hp = player->max_hp;
  player->mana = player->max_mana;
  player->stamina = player->max_stamina;
  rvn_coop_world_policy(&s->coop);
  rvn_coop_world_solve_camera(&s->coop);
  return 0;
}

struct mp_wbuf {
  uint8_t *data;
  size_t len, cap;
};

struct mp_rbuf {
  const uint8_t *data;
  size_t len;
};

static int w_bytes(struct mp_wbuf *wb, const void *data, size_t len)
{
  if (len > SIZE_MAX - wb->len) return -1;
  size_t need = wb->len + len;
  if (need > wb->cap) {
    size_t cap = wb->cap <= SIZE_MAX / 2 ? wb->cap * 2 : need;
    if (cap < 128) cap = 128;
    if (cap < need) cap = need;
    uint8_t *next = realloc(wb->data, cap);
    if (!next) return -1;
    wb->data = next;
    wb->cap = cap;
  }
  if (len) memcpy(wb->data + wb->len, data, len);
  wb->len = need;
  return 0;
}

static int w_u8(struct mp_wbuf *wb, uint8_t value)
{ return w_bytes(wb, &value, sizeof(value)); }

static int w_u32(struct mp_wbuf *wb, uint32_t value)
{
  uint8_t bytes[4];
  for (size_t i = 0; i < sizeof(bytes); ++i) bytes[i] = (uint8_t)(value >> (8 * i));
  return w_bytes(wb, bytes, sizeof(bytes));
}

static int w_u64(struct mp_wbuf *wb, uint64_t value)
{
  uint8_t bytes[8];
  for (size_t i = 0; i < sizeof(bytes); ++i) bytes[i] = (uint8_t)(value >> (8 * i));
  return w_bytes(wb, bytes, sizeof(bytes));
}

static int r_bytes(struct mp_rbuf *rb, void *out, size_t len)
{
  if (len > rb->len) return -1;
  if (len) {
    memcpy(out, rb->data, len);
    rb->data += len;
    rb->len -= len;
  }
  return 0;
}

static int r_u8(struct mp_rbuf *rb, uint8_t *out)
{ return r_bytes(rb, out, sizeof(*out)); }

static int r_u32(struct mp_rbuf *rb, uint32_t *out)
{
  uint8_t bytes[4];
  if (r_bytes(rb, bytes, sizeof(bytes))) return -1;
  *out = 0;
  for (size_t i = 0; i < sizeof(bytes); ++i) *out |= (uint32_t)bytes[i] << (8 * i);
  return 0;
}

static int r_u64(struct mp_rbuf *rb, uint64_t *out)
{
  uint8_t bytes[8];
  if (r_bytes(rb, bytes, sizeof(bytes))) return -1;
  *out = 0;
  for (size_t i = 0; i < sizeof(bytes); ++i) *out |= (uint64_t)bytes[i] << (8 * i);
  return 0;
}

static inline int ensure_dir(const char *dir)
{
  struct stat st;
  return mkdir(dir, 0777) == 0 ||
         (errno == EEXIST && stat(dir, &st) == 0 && S_ISDIR(st.st_mode));
}

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

static int sync_parent_dir(const char *path)
{
  char parent[PATH_MAX];
  const char *dir = ".";
  const char *slash = strrchr(path, '/');
  if (slash == path) {
    dir = "/";
  } else if (slash) {
    size_t len = (size_t)(slash - path);
    if (len >= sizeof parent) return -1;
    memcpy(parent, path, len);
    parent[len] = '\0';
    dir = parent;
  }
  int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return -1;
  int rc;
  do { rc = fsync(fd); } while (rc < 0 && errno == EINTR);
  if (rc < 0 && errno == EINVAL) rc = 0;
  if (close(fd) != 0) rc = -1;
  return rc;
}

enum mp_atomic_result { MP_ATOMIC_ERROR = -1, MP_ATOMIC_OK, MP_ATOMIC_UNSYNCED };

static enum mp_atomic_result write_atomic_file(const char *path, const void *data, size_t len)
{
  char tmp[PATH_MAX];
  int n = snprintf(tmp, sizeof tmp, "%s.XXXXXX", path);
  if (n < 0 || (size_t)n >= sizeof tmp) return MP_ATOMIC_ERROR;
  int fd = mkstemp(tmp);
  if (fd < 0) return MP_ATOMIC_ERROR;
  FILE *fp = fdopen(fd, "wb");
  if (!fp) {
    close(fd);
    unlink(tmp);
    return MP_ATOMIC_ERROR;
  }

  int ok = fwrite(data, 1, len, fp) == len &&
           fflush(fp) == 0 && fsync(fileno(fp)) == 0;
  if (fclose(fp) != 0) ok = 0;
  if (!ok || rename(tmp, path) != 0) {
    unlink(tmp);
    return MP_ATOMIC_ERROR;
  }
  return sync_parent_dir(path) == 0 ? MP_ATOMIC_OK : MP_ATOMIC_UNSYNCED;
}

static uint64_t hash_bytes(const void *data, size_t len)
{
  struct rvn_hash hs;
  rvn_hash_init(&hs);
  rvn_hash_bytes(&hs, data, len);
  return rvn_hash_digest(&hs);
}

/* A positive result denotes a missing or invalid file. */
static int read_file_checked(const char *path, uint8_t **out_buf, struct mp_rbuf *out_rb)
{
  FILE *fp = fopen(path, "rb");
  if (!fp) return errno == ENOENT ? 1 : -1;
  long size = fseek(fp, 0, SEEK_END) == 0 ? ftell(fp) : -1;
  uint8_t *buf = NULL;
  int ok = 0;
  int io_error = size < 0;
  if (size >= 16 && size <= 1048576u) {
    if (fseek(fp, 0, SEEK_SET) != 0 || !(buf = malloc((size_t)size))) {
      io_error = 1;
    } else {
      ok = fread(buf, 1, (size_t)size, fp) == (size_t)size && fgetc(fp) == EOF;
      io_error = ferror(fp);
    }
  }
  if (fclose(fp) != 0) io_error = 1;
  if (ok && !io_error) {
    size_t len = (size_t)size - 8u;
    struct mp_rbuf tail = {buf + len, 8u};
    uint64_t expected;
    if (r_u64(&tail, &expected) == 0 && expected == hash_bytes(buf, len)) {
      *out_buf = buf;
      *out_rb = (struct mp_rbuf){buf, len};
      return 0;
    }
  }
  free(buf);
  return io_error ? -1 : 1;
}

static int w_checksum_finish(struct mp_wbuf *wb)
{
  return w_u64(wb, hash_bytes(wb->data, wb->len));
}

static int char_fields_valid(const struct rvn_mp_char *c)
{
  return memchr(c->name, '\0', sizeof c->name) &&
         memchr(c->archetype, '\0', sizeof c->archetype) &&
         c->pk_opt_in <= 1 && c->view_opt_in <= 1 && c->host_validated <= 1 &&
         c->has_equipment <= 1 && c->corpse_present <= 1 &&
         c->base_hp >= 0 && c->base_mana >= 0 && c->base_stamina >= 0 &&
         c->item_count <= RVN_MP_MAX_ITEMS;
}

static int pack_char(struct mp_wbuf *wb, const struct rvn_mp_char *c)
{
  if (!char_fields_valid(c) ||
      w_bytes(wb, c->name, sizeof c->name) || w_bytes(wb, c->archetype, sizeof c->archetype) ||
      w_u32(wb, c->level) || w_u32(wb, c->exp) || w_u32(wb, c->gold))
    return -1;
  const int32_t stats[] = {c->strn, c->cons, c->agil, c->rflx, c->mind, c->luck};
  for (size_t i = 0; i < sizeof stats / sizeof stats[0]; ++i)
    if (w_u32(wb, (uint32_t)stats[i])) return -1;
  if (w_u8(wb, c->pk_opt_in) || w_u8(wb, c->view_opt_in) ||
      w_u8(wb, c->host_validated) || w_u8(wb, c->has_equipment) ||
      w_u32(wb, c->kills) || w_u32(wb, c->deaths) || w_u32(wb, c->corpse_gold) ||
      w_u8(wb, c->corpse_present) || w_u64(wb, c->chr_source_hash) ||
      w_u32(wb, (uint32_t)c->corpse_x) || w_u32(wb, (uint32_t)c->corpse_y) ||
      w_u32(wb, (uint32_t)c->corpse_z) || w_u32(wb, (uint32_t)c->corpse_level) ||
      w_u64(wb, c->join_key_hash) ||
      w_u32(wb, (uint32_t)c->base_hp) || w_u32(wb, (uint32_t)c->base_mana) ||
      w_u32(wb, (uint32_t)c->base_stamina) || w_u32(wb, c->item_count))
    return -1;
  for (uint32_t i = 0; i < c->item_count; ++i) {
    const struct rvn_mp_item *item = &c->items[i];
    uint8_t class_id[] = {(uint8_t)item->class_id, (uint8_t)(item->class_id >> 8)};
    if (w_bytes(wb, class_id, sizeof class_id) ||
        w_u32(wb, item->type_id) || w_u32(wb, item->amount))
      return -1;
  }
  return 0;
}

static int r_i32(struct mp_rbuf *rb, int32_t *out);

static int unpack_char(struct mp_rbuf *rb, struct rvn_mp_char *out)
{
  if (r_bytes(rb, out->name, sizeof out->name) ||
      r_bytes(rb, out->archetype, sizeof out->archetype) ||
      r_u32(rb, &out->level) || r_u32(rb, &out->exp) || r_u32(rb, &out->gold))
    return -1;
  int32_t *stats[] = {&out->strn, &out->cons, &out->agil, &out->rflx, &out->mind, &out->luck};
  for (size_t i = 0; i < sizeof stats / sizeof stats[0]; ++i) {
    uint32_t value;
    if (r_u32(rb, &value)) return -1;
    *stats[i] = value <= INT32_MAX ? (int32_t)value : -1 - (int32_t)(UINT32_MAX - value);
  }
  if (r_u8(rb, &out->pk_opt_in) || r_u8(rb, &out->view_opt_in) ||
      r_u8(rb, &out->host_validated) || r_u8(rb, &out->has_equipment) ||
      r_u32(rb, &out->kills) || r_u32(rb, &out->deaths) || r_u32(rb, &out->corpse_gold) ||
      r_u8(rb, &out->corpse_present) || r_u64(rb, &out->chr_source_hash))
    return -1;
  /* Older character files end after chr_source_hash or join_key_hash. */
  if (rb->len && (r_i32(rb, &out->corpse_x) || r_i32(rb, &out->corpse_y) ||
                  r_i32(rb, &out->corpse_z) || r_i32(rb, &out->corpse_level) ||
                  r_u64(rb, &out->join_key_hash)))
    return -1;
  out->base_hp = out->base_mana = out->base_stamina = 0;
  out->item_count = 0;
  if (rb->len) {
    if (r_i32(rb, &out->base_hp) || r_i32(rb, &out->base_mana) ||
        r_i32(rb, &out->base_stamina) || r_u32(rb, &out->item_count) ||
        out->item_count > RVN_MP_MAX_ITEMS)
      return -1;
    for (uint32_t i = 0; i < out->item_count; ++i) {
      struct rvn_mp_item *item = &out->items[i];
      uint8_t class_id[2];
      if (r_bytes(rb, class_id, sizeof class_id) ||
          r_u32(rb, &item->type_id) || r_u32(rb, &item->amount))
        return -1;
      item->class_id = chr_u16(class_id);
    }
  }
  return char_fields_valid(out) ? 0 : -1;
}

static int serialize_char_file(const struct rvn_mp_char *c, struct mp_wbuf *wb,
                               uint64_t *hash_opt)
{
  if (!c || !c->name[0] || w_bytes(wb, "RVNC", 4) || w_u32(wb, 1u) ||
      pack_char(wb, c) || w_checksum_finish(wb)) return -1;
  if (hash_opt) *hash_opt = hash_bytes(wb->data, wb->len);
  return 0;
}

int rvn_mp_char_save_file(const struct rvn_mp_char *c, const char *path)
{
  if (!path) return -1;
  struct mp_wbuf wb = {0};
  int rc = -1;
  if (!serialize_char_file(c, &wb, NULL) && write_atomic_file(path, wb.data, wb.len) == MP_ATOMIC_OK)
    rc = 0;
  free(wb.data);
  return rc;
}

static int load_char_file(const char *path, const uint64_t *expected_hash_opt,
                          struct rvn_mp_char *out)
{
  uint8_t *buf;
  struct mp_rbuf rb;
  if (!path || !out || read_file_checked(path, &buf, &rb)) return -1;
  char magic[4];
  uint32_t version;
  struct rvn_mp_char tmp = {0};
  int ok = (!expected_hash_opt || hash_bytes(buf, rb.len + 8u) == *expected_hash_opt) &&
           !r_bytes(&rb, magic, sizeof magic) && memcmp(magic, "RVNC", sizeof magic) == 0 &&
           !r_u32(&rb, &version) && version == 1u &&
           !unpack_char(&rb, &tmp) && rb.len == 0 && tmp.name[0];
  free(buf);
  if (!ok) return -1;
  *out = tmp;
  return 0;
}

static int load_char_file_hashed(const char *path, uint64_t expected_hash,
                                 struct rvn_mp_char *out)
{
  return load_char_file(path, &expected_hash, out);
}

int rvn_mp_char_load_file(const char *path, struct rvn_mp_char *out)
{
  return load_char_file(path, NULL, out);
}

static int w_i32(struct mp_wbuf *wb, int32_t v) { return w_u32(wb, (uint32_t)v); }

static int opts_fields_valid(const struct rvn_mp_opts *o, uint32_t max_players_cap)
{
  return memchr(o->game_name, '\0', sizeof o->game_name) &&
         memchr(o->host_name, '\0', sizeof o->host_name) &&
         (uint32_t)o->viewing <= 2u && (uint32_t)o->pking <= 2u &&
         (uint32_t)o->access <= 3u && (uint32_t)o->res_penalty <= 2u &&
         o->exp_penalty_pct <= 100u &&
         o->max_players >= 1u && o->max_players <= max_players_cap &&
         o->admit_new <= 1u;
}

/* The high bit marks the join-key field. Legacy admit_new uses only bit 0. */
#define MP_OPTS_JOIN_KEY_MARKER 0x80u

static int pack_opts(struct mp_wbuf *wb, const struct rvn_mp_opts *o,
                     uint32_t max_players_cap)
{
  return !opts_fields_valid(o, max_players_cap) ||
         w_bytes(wb, o->game_name, sizeof o->game_name) ||
         w_bytes(wb, o->host_name, sizeof o->host_name) ||
         w_u32(wb, o->session_flags) || w_i32(wb, o->viewing) ||
         w_i32(wb, o->pking) || w_i32(wb, o->access) || w_i32(wb, o->res_penalty) ||
         w_i32(wb, o->exp_penalty_pct) || w_i32(wb, o->min_level) ||
         w_i32(wb, o->max_level) || w_i32(wb, o->max_players) ||
         w_i32(wb, o->max_online) || w_u8(wb, (uint8_t)(o->admit_new | MP_OPTS_JOIN_KEY_MARKER)) ||
         w_i32(wb, o->startpos_idx) || w_u64(wb, o->join_key_hash);
}

static int pack_mod(struct mp_wbuf *wb, const struct rvn_mp_module *m)
{
  if (!mod_fields_valid(m) ||
      w_bytes(wb, m->dir_name, sizeof m->dir_name) ||
      w_bytes(wb, m->display_name, sizeof m->display_name) ||
      w_bytes(wb, m->desc, sizeof m->desc) || w_u32(wb, m->unique_id) ||
      w_u32(wb, m->flags) || pack_opts(wb, &m->defaults, 256u) ||
      w_i32(wb, m->min_hours) || w_i32(wb, m->max_hours) ||
      w_u32(wb, m->startpos_count)) return -1;
  for (size_t i = 0; i < (size_t)m->startpos_count; ++i) {
    if (w_bytes(wb, m->startpos[i].name, sizeof m->startpos[i].name) ||
        w_i32(wb, m->startpos[i].level) || w_u32(wb, m->startpos[i].point_count))
      return -1;
    for (size_t j = 0; j < (size_t)m->startpos[i].point_count; ++j) {
      if (w_i32(wb, m->startpos[i].points[j].x) || w_i32(wb, m->startpos[i].points[j].y) ||
          w_i32(wb, m->startpos[i].points[j].z)) return -1;
    }
  }
  return 0;
}

static int pack_coop(struct mp_wbuf *wb, const struct rvn_coop_world *c)
{
  if (w_u8(wb, c->on) || w_i32(wb, c->owner) || w_i32(wb, c->host) ||
      w_u8(wb, c->cam_frozen) || w_u8(wb, c->paused) || w_u8(wb, c->split) ||
      w_i32(wb, c->pend_from) || w_i32(wb, c->pend_to) ||
      w_u8(wb, c->pend_accept) || w_u8(wb, c->owner_transition) ||
      w_i32(wb, c->vw) || w_i32(wb, c->vh) || w_i32(wb, c->zoom_shift) ||
      w_i32(wb, c->cam_x) || w_i32(wb, c->cam_y) ||
      w_i32(wb, c->actor_bx) || w_i32(wb, c->actor_by)) return -1;
  for (unsigned i = 0; i < 4; ++i) {
    const struct rvn_coop_seat *seat = &c->seats[i];
    if (w_u8(wb, seat->active) || w_u8(wb, seat->connected) || w_u8(wb, seat->alive) ||
        w_i32(wb, seat->nav.walker.x) || w_i32(wb, seat->nav.walker.y) ||
        w_i32(wb, seat->nav.walker.z) || w_i32(wb, seat->nav.walker.step_up) ||
        w_i32(wb, seat->nav.walker.step_down) || w_i32(wb, seat->nav.level) ||
        w_i32(wb, seat->nav.facing) || w_u32(wb, seat->nav.anim_tick) ||
        w_i32(wb, seat->nav.target_entity) || w_i32(wb, seat->nav.goal_x) ||
        w_i32(wb, seat->nav.goal_y) || w_u8(wb, seat->nav.has_goal) ||
        w_u8(wb, seat->nav.moving) || w_i32(wb, seat->hp) || w_i32(wb, seat->max_hp) ||
        w_i32(wb, seat->stamina) || w_i32(wb, seat->max_stamina) ||
        w_i32(wb, seat->mana) || w_i32(wb, seat->max_mana) ||
        w_u32(wb, seat->leash_alters)) return -1;
  }
  return w_u64(wb, c->tick) || w_u64(wb, c->split_tick);
}

static int session_save_valid(const struct rvn_mp_session *s)
{
  for (unsigned i = 0; i < RVN_MP_SEATS; ++i) {
    const struct rvn_coop_seat *seat = &s->coop.seats[i];
    int assigned = s->seat_device[i] != RVN_MP_DEV_NONE;
    if (s->seat_ready[i] > 1u ||
        (s->coop.on && seat->active &&
         (!s->seat_ready[i] || seat->connected != assigned))) return 0;
    if (!s->seat_ready[i] || !assigned) continue;
    for (unsigned j = 0; j < i; ++j) {
      if (s->seat_ready[j] && s->seat_device[j] == s->seat_device[i]) return 0;
    }
  }
  return 1;
}

static void unlock_session_dir(int lock_fd)
{
  if (lock_fd >= 0) close(lock_fd);
  (void)pthread_mutex_unlock(&mp_dir_lock);
}

static int lock_session_dir(const char *dir, int write_lock)
{
  if (pthread_mutex_lock(&mp_dir_lock) != 0) return -1;
  char lock_path[PATH_MAX];
  int n = snprintf(lock_path, sizeof lock_path, "%s/.mp_save.lock", dir);
  if (n < 0 || (size_t)n >= sizeof lock_path) {
    unlock_session_dir(-1);
    return -1;
  }

  if (!write_lock) {
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
      unlock_session_dir(-1);
      return -1;
    }
  }

  int fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (!write_lock && fd < 0 && (errno == EROFS || errno == EACCES)) {
    fd = open(lock_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 && errno == ENOENT) return -2;
  }
  if (fd < 0) {
    unlock_session_dir(fd);
    return -1;
  }

  struct flock fl = {
    .l_type = write_lock ? F_WRLCK : F_RDLCK,
    .l_whence = SEEK_SET,
    .l_start = 0,
    .l_len = 0
  };
  int result;
  do {
    result = fcntl(fd, F_SETLKW, &fl);
  } while (result < 0 && errno == EINTR);
  if (result < 0) {
    unlock_session_dir(fd);
    return -1;
  }
  return fd;
}

static int session_save_locked(const struct rvn_mp_session *s, const char *dir)
{
  char path[PATH_MAX];
  int n = snprintf(path, sizeof path, "%s/mp_session.rvns", dir);
  if (n < 0 || (size_t)n >= sizeof path) return -1;

  uint64_t old_gen = 0;
  uint8_t *buf;
  struct mp_rbuf rb;
  int read_result = read_file_checked(path, &buf, &rb);
  if (read_result < 0) return -1;
  if (read_result == 0) {
    char magic[4];
    uint32_t version;
    uint64_t g;
    if (!r_bytes(&rb, magic, sizeof magic) && memcmp(magic, "RVMS", sizeof magic) == 0 &&
        !r_u32(&rb, &version) && version == 1u && !r_u64(&rb, &g) && g >= 1u)
      old_gen = g;
    free(buf);
  }
  if (old_gen == UINT64_MAX) return -1;
  uint64_t next_gen = old_gen + 1u;
  uint64_t seat_hash[RVN_MP_SEATS] = {0};
  struct mp_wbuf chars[RVN_MP_SEATS] = {0};
  char seat_paths[RVN_MP_SEATS][sizeof path];
  int failed = 0;
  for (unsigned i = 0; !failed && i < RVN_MP_SEATS; ++i) {
    if (!s->seat_ready[i]) continue;
    n = snprintf(seat_paths[i], sizeof seat_paths[i], "%s/seat_%" PRIu64 "_%u.rvnc",
                 dir, next_gen, i);
    failed = n < 0 || (size_t)n >= sizeof seat_paths[i] ||
             serialize_char_file(&s->chars[i], &chars[i], &seat_hash[i]);
  }

  struct mp_wbuf wb = {0};
  if (!failed)
    failed = w_bytes(&wb, "RVMS", 4) || w_u32(&wb, 1u) || w_u64(&wb, next_gen);
  for (unsigned i = 0; !failed && i < RVN_MP_SEATS; ++i)
    failed = w_u64(&wb, seat_hash[i]);
  if (!failed)
    failed = pack_mod(&wb, &s->mod) || pack_opts(&wb, &s->opts, RVN_MP_SEATS) ||
             pack_coop(&wb, &s->coop);
  for (unsigned i = 0; !failed && i < RVN_MP_SEATS; ++i)
    failed = w_u8(&wb, s->seat_device[i]);
  for (unsigned i = 0; !failed && i < RVN_MP_SEATS; ++i)
    failed = w_u8(&wb, s->seat_ready[i]);
  if (!failed)
    failed = w_i32(&wb, s->active_level) || w_u64(&wb, s->rng_seed) ||
             w_u64(&wb, s->tick) || w_checksum_finish(&wb);
  uint8_t written[RVN_MP_SEATS] = {0};
  for (unsigned i = 0; !failed && i < RVN_MP_SEATS; ++i) {
    if (!s->seat_ready[i]) continue;
    enum mp_atomic_result result = write_atomic_file(seat_paths[i], chars[i].data, chars[i].len);
    written[i] = result != MP_ATOMIC_ERROR;
    failed = result != MP_ATOMIC_OK;
  }
  for (unsigned i = 0; i < RVN_MP_SEATS; ++i)
    free(chars[i].data);

  enum mp_atomic_result commit = MP_ATOMIC_ERROR;
  if (!failed)
    commit = write_atomic_file(path, wb.data, wb.len);
  free(wb.data);
  if (commit == MP_ATOMIC_ERROR) {
    for (unsigned i = 0; i < RVN_MP_SEATS; ++i) {
      if (written[i]) (void)unlink(seat_paths[i]);
    }
    return -1;
  }
  /* The rename is visible, but either generation may survive a crash. */
  if (commit == MP_ATOMIC_UNSYNCED) return -1;

  if (old_gen > 0) {
    char seat_path[sizeof path];
    for (unsigned i = 0; i < RVN_MP_SEATS; ++i) {
      n = snprintf(seat_path, sizeof seat_path, "%s/seat_%" PRIu64 "_%u.rvnc", dir, old_gen, i);
      if (n >= 0 && (size_t)n < sizeof seat_path) (void)unlink(seat_path);
    }
    (void)sync_parent_dir(path);
  }
  return 0;
}

int rvn_mp_session_save_dir(const struct rvn_mp_session *s, const char *dir)
{
  if (!s || !dir || !*dir || !session_save_valid(s) || !ensure_dir(dir)) return -1;
  int lock_fd = lock_session_dir(dir, 1);
  if (lock_fd < 0) return -1;
  int result = session_save_locked(s, dir);
  unlock_session_dir(lock_fd);
  return result;
}

static int r_i32(struct mp_rbuf *rb, int32_t *v)
{
  uint32_t u;
  if (r_u32(rb, &u)) return -1;
  *v = u <= INT32_MAX ? (int32_t)u : -1 - (int32_t)(UINT32_MAX - u);
  return 0;
}

static int unpack_opts(struct mp_rbuf *rb, struct rvn_mp_opts *o, uint32_t max_players_cap)
{
  int32_t viewing, pking, access, res_penalty;
  if (r_bytes(rb, o->game_name, sizeof o->game_name) ||
      r_bytes(rb, o->host_name, sizeof o->host_name) ||
      r_u32(rb, &o->session_flags) || r_i32(rb, &viewing) || r_i32(rb, &pking) ||
      r_i32(rb, &access) || r_i32(rb, &res_penalty) ||
      r_u32(rb, &o->exp_penalty_pct) ||
      r_u32(rb, &o->min_level) || r_u32(rb, &o->max_level) ||
      r_u32(rb, &o->max_players) || r_u32(rb, &o->max_online) ||
      r_u8(rb, &o->admit_new) ||
      r_u32(rb, &o->startpos_idx)) return -1;
  o->join_key_hash = 0;
  if (o->admit_new & MP_OPTS_JOIN_KEY_MARKER) {
    o->admit_new &= (uint8_t)~MP_OPTS_JOIN_KEY_MARKER;
    if (r_u64(rb, &o->join_key_hash)) return -1;
  }
  o->viewing = viewing;
  o->pking = pking;
  o->access = access;
  o->res_penalty = res_penalty;
  return opts_fields_valid(o, max_players_cap) ? 0 : -1;
}

static int unpack_mod(struct mp_rbuf *rb, struct rvn_mp_module *m)
{
  if (r_bytes(rb, m->dir_name, sizeof m->dir_name) ||
      !memchr(m->dir_name, '\0', sizeof m->dir_name) ||
      r_bytes(rb, m->display_name, sizeof m->display_name) ||
      !memchr(m->display_name, '\0', sizeof m->display_name) ||
      r_bytes(rb, m->desc, sizeof m->desc) || !memchr(m->desc, '\0', sizeof m->desc) ||
      r_u32(rb, &m->unique_id) || r_u32(rb, &m->flags) || unpack_opts(rb, &m->defaults, 256u) ||
      r_u32(rb, &m->min_hours) || r_u32(rb, &m->max_hours) ||
      r_u32(rb, &m->startpos_count) || m->startpos_count > 16) return -1;
  for (size_t i = 0; i < (size_t)m->startpos_count; ++i) {
    if (r_bytes(rb, m->startpos[i].name, sizeof m->startpos[i].name) ||
        !memchr(m->startpos[i].name, '\0', sizeof m->startpos[i].name) ||
        r_i32(rb, &m->startpos[i].level) ||
        r_u32(rb, &m->startpos[i].point_count) || m->startpos[i].point_count > 8)
      return -1;
    for (size_t j = 0; j < (size_t)m->startpos[i].point_count; ++j) {
      if (r_i32(rb, &m->startpos[i].points[j].x) || r_i32(rb, &m->startpos[i].points[j].y) ||
          r_i32(rb, &m->startpos[i].points[j].z)) return -1;
    }
  }
  return 0;
}

static int unpack_coop(struct mp_rbuf *rb, struct rvn_coop_world *c)
{
  int32_t owner, host, pend_from, pend_to;
  if (r_u8(rb, &c->on) || c->on > 1 || r_i32(rb, &owner) ||
      ((uint32_t)owner >= RVN_MP_SEATS && owner != RVN_SEAT_NONE) ||
      r_i32(rb, &host) || (uint32_t)host >= RVN_MP_SEATS ||
      r_u8(rb, &c->cam_frozen) || c->cam_frozen > 1 ||
      r_u8(rb, &c->paused) || c->paused > 1 || r_u8(rb, &c->split) || c->split > 1 ||
      r_i32(rb, &pend_from) || ((uint32_t)pend_from >= RVN_MP_SEATS && pend_from != RVN_SEAT_NONE) ||
      r_i32(rb, &pend_to) || ((uint32_t)pend_to >= RVN_MP_SEATS && pend_to != RVN_SEAT_NONE) ||
      r_u8(rb, &c->pend_accept) || c->pend_accept > 1 ||
      r_u8(rb, &c->owner_transition) || c->owner_transition > 1 ||
      r_i32(rb, &c->vw) || r_i32(rb, &c->vh) || r_i32(rb, &c->zoom_shift) ||
      r_i32(rb, &c->cam_x) || r_i32(rb, &c->cam_y) ||
      r_i32(rb, &c->actor_bx) || r_i32(rb, &c->actor_by)) return -1;
  c->owner = owner;
  c->host = host;
  c->pend_from = pend_from;
  c->pend_to = pend_to;
  for (unsigned i = 0; i < RVN_MP_SEATS; ++i) {
    struct rvn_coop_seat *seat = &c->seats[i];
    int32_t facing;
    if (r_u8(rb, &seat->active) || seat->active > 1 ||
        r_u8(rb, &seat->connected) || seat->connected > 1 ||
        r_u8(rb, &seat->alive) || seat->alive > 1 ||
        r_i32(rb, &seat->nav.walker.x) || r_i32(rb, &seat->nav.walker.y) ||
        r_i32(rb, &seat->nav.walker.z) || r_i32(rb, &seat->nav.walker.step_up) ||
        r_i32(rb, &seat->nav.walker.step_down) || r_i32(rb, &seat->nav.level) ||
        r_i32(rb, &facing) || (uint32_t)facing > RVN_FACE_NW ||
        r_u32(rb, &seat->nav.anim_tick) || r_u32(rb, &seat->nav.target_entity) ||
        r_i32(rb, &seat->nav.goal_x) || r_i32(rb, &seat->nav.goal_y) ||
        r_u8(rb, &seat->nav.has_goal) || seat->nav.has_goal > 1 ||
        r_u8(rb, &seat->nav.moving) || seat->nav.moving > 1 ||
        r_i32(rb, &seat->hp) || r_i32(rb, &seat->max_hp) ||
        r_i32(rb, &seat->stamina) || r_i32(rb, &seat->max_stamina) ||
        r_i32(rb, &seat->mana) || r_i32(rb, &seat->max_mana) ||
        r_u32(rb, &seat->leash_alters)) return -1;
    seat->nav.facing = facing;
  }
  return r_u64(rb, &c->tick) || r_u64(rb, &c->split_tick);
}

static int session_load_locked(const char *dir, struct rvn_mp_session *out)
{
  char path[PATH_MAX];
  int n = snprintf(path, sizeof path, "%s/mp_session.rvns", dir);
  if (n < 0 || (size_t)n >= sizeof path) return -1;

  struct rvn_mp_session tmp = {0};
  uint8_t *buf;
  struct mp_rbuf rb;
  if (read_file_checked(path, &buf, &rb)) return -1;
  char magic[4];
  uint32_t version;
  uint64_t save_gen;
  uint64_t seat_hash[RVN_MP_SEATS];
  int failed = r_bytes(&rb, magic, sizeof magic) || memcmp(magic, "RVMS", sizeof magic) ||
               r_u32(&rb, &version) || version != 1u || r_u64(&rb, &save_gen) || save_gen < 1u;
  for (unsigned i = 0; !failed && i < RVN_MP_SEATS; ++i)
    failed = r_u64(&rb, &seat_hash[i]);
  if (!failed)
    failed = unpack_mod(&rb, &tmp.mod) || tmp.mod.dir_name[0] == '\0' ||
             unpack_opts(&rb, &tmp.opts, RVN_MP_SEATS) || unpack_coop(&rb, &tmp.coop);
  for (unsigned i = 0; !failed && i < RVN_MP_SEATS; ++i)
    failed = r_u8(&rb, &tmp.seat_device[i]);
  for (unsigned i = 0; !failed && i < RVN_MP_SEATS; ++i) {
    failed = r_u8(&rb, &tmp.seat_ready[i]) || tmp.seat_ready[i] > 1 ||
             (!tmp.seat_ready[i] && seat_hash[i] != 0);
    if (!failed && tmp.coop.on && tmp.coop.seats[i].active)
      failed = !tmp.seat_ready[i] ||
               tmp.coop.seats[i].connected != (tmp.seat_device[i] != RVN_MP_DEV_NONE);
    if (!failed && tmp.seat_ready[i] && tmp.seat_device[i] != RVN_MP_DEV_NONE) {
      for (unsigned j = 0; !failed && j < i; ++j)
        failed = tmp.seat_ready[j] && tmp.seat_device[j] == tmp.seat_device[i];
    }
  }
  if (!failed)
    failed = r_i32(&rb, &tmp.active_level) || r_u64(&rb, &tmp.rng_seed) ||
             r_u64(&rb, &tmp.tick) || rb.len != 0;
  free(buf);
  if (failed) return -1;

  for (unsigned i = 0; i < RVN_MP_SEATS; ++i) {
    if (!tmp.seat_ready[i]) continue;
    n = snprintf(path, sizeof path, "%s/seat_%" PRIu64 "_%u.rvnc", dir, save_gen, i);
    if (n < 0 || (size_t)n >= sizeof path ||
        load_char_file_hashed(path, seat_hash[i], &tmp.chars[i]))
      return -1;
  }
  *out = tmp;
  return 0;
}

int rvn_mp_session_load_dir(const char *dir, struct rvn_mp_session *out)
{
  if (!dir || !*dir || !out) return -1;
  int lock_fd = lock_session_dir(dir, 0);
  if (lock_fd == -1) return -1;
  int result = session_load_locked(dir, out);
  unlock_session_dir(lock_fd);
  return result;
}

uint64_t rvn_mp_session_digest(const struct rvn_mp_session *s)
{
  if (!s) return 0;
  struct rvn_hash hs;
  rvn_hash_init(&hs);
  rvn_hash_u64(&hs, rvn_mp_module_hash(&s->mod));

  const struct rvn_mp_opts *o = &s->opts;
  rvn_hash_bytes(&hs, o->game_name, sizeof o->game_name);
  rvn_hash_bytes(&hs, o->host_name, sizeof o->host_name);
  rvn_hash_u32(&hs, o->session_flags);
  rvn_hash_u32(&hs, (uint32_t)o->viewing);
  rvn_hash_u32(&hs, (uint32_t)o->pking);
  rvn_hash_u32(&hs, (uint32_t)o->access);
  rvn_hash_u32(&hs, (uint32_t)o->res_penalty);
  rvn_hash_u32(&hs, (uint32_t)o->exp_penalty_pct);
  rvn_hash_u32(&hs, (uint32_t)o->min_level);
  rvn_hash_u32(&hs, (uint32_t)o->max_level);
  rvn_hash_u32(&hs, (uint32_t)o->max_players);
  rvn_hash_u32(&hs, (uint32_t)o->max_online);
  rvn_hash_u32(&hs, o->admit_new);
  rvn_hash_u32(&hs, (uint32_t)o->startpos_idx);
  rvn_hash_u64(&hs, o->join_key_hash);
  rvn_coop_world_hash(&s->coop, &hs);

  for (unsigned i = 0; i < RVN_MP_SEATS; ++i) {
    const struct rvn_mp_char *c = &s->chars[i];
    rvn_hash_bytes(&hs, c->name, sizeof c->name);
    rvn_hash_bytes(&hs, c->archetype, sizeof c->archetype);
    rvn_hash_u32(&hs, c->level);
    rvn_hash_u32(&hs, c->exp);
    rvn_hash_u32(&hs, c->gold);
    rvn_hash_u32(&hs, (uint32_t)c->strn);
    rvn_hash_u32(&hs, (uint32_t)c->cons);
    rvn_hash_u32(&hs, (uint32_t)c->agil);
    rvn_hash_u32(&hs, (uint32_t)c->rflx);
    rvn_hash_u32(&hs, (uint32_t)c->mind);
    rvn_hash_u32(&hs, (uint32_t)c->luck);
    rvn_hash_u32(&hs, c->pk_opt_in);
    rvn_hash_u32(&hs, c->view_opt_in);
    rvn_hash_u32(&hs, c->host_validated);
    rvn_hash_u32(&hs, c->has_equipment);
    rvn_hash_u32(&hs, c->kills);
    rvn_hash_u32(&hs, c->deaths);
    rvn_hash_u32(&hs, c->corpse_gold);
    rvn_hash_u32(&hs, c->corpse_present);
    rvn_hash_u64(&hs, c->chr_source_hash);
    rvn_hash_u32(&hs, (uint32_t)c->corpse_x);
    rvn_hash_u32(&hs, (uint32_t)c->corpse_y);
    rvn_hash_u32(&hs, (uint32_t)c->corpse_z);
    rvn_hash_u32(&hs, (uint32_t)c->corpse_level);
    rvn_hash_u64(&hs, c->join_key_hash);
    rvn_hash_u32(&hs, (uint32_t)c->base_hp);
    rvn_hash_u32(&hs, (uint32_t)c->base_mana);
    rvn_hash_u32(&hs, (uint32_t)c->base_stamina);
    rvn_hash_u32(&hs, c->item_count);
    for (uint32_t j = 0; j < c->item_count && j < RVN_MP_MAX_ITEMS; ++j) {
      const struct rvn_mp_item *item = &c->items[j];
      rvn_hash_u32(&hs, item->class_id);
      rvn_hash_u32(&hs, item->type_id);
      rvn_hash_u32(&hs, item->amount);
    }
  }

  rvn_hash_bytes(&hs, s->seat_device, sizeof s->seat_device);
  rvn_hash_bytes(&hs, s->seat_ready, sizeof s->seat_ready);
  rvn_hash_u32(&hs, (uint32_t)s->active_level);
  rvn_hash_u64(&hs, s->rng_seed);
  rvn_hash_u64(&hs, s->tick);
  return rvn_hash_digest(&hs);
}
