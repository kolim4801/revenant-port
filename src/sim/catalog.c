/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/catalog.h"

#include "core/core.h"
#include "fmt/def.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static unsigned char ascii_lower(unsigned char c) {
  return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static int ascii_incmp(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    int diff = ascii_lower((unsigned char)a[i]) - ascii_lower((unsigned char)b[i]);
    if (diff || !a[i])
      return diff;
  }
  return 0;
}

static int ascii_icmp(const char *a, const char *b) {
  return ascii_incmp(a, b, SIZE_MAX);
}

static int ascii_contains_ci(const char *s, const char *needle) {
  if (!s || !needle)
    return 0;
  for (; *s; ++s) {
    const char *a = s, *b = needle;
    while (*a && *b && ascii_lower((unsigned char)*a) == ascii_lower((unsigned char)*b)) {
      ++a;
      ++b;
    }
    if (!*b)
      return 1;
  }
  return 0;
}

static int ident_is(const struct rvn_def *d, uint32_t i, const char *word) {
  return d->tokens[i].kind == RVN_DEF_TOK_IDENT &&
         !ascii_icmp(rvn_def_tok_text(d, i), word);
}

const char *rvn_catalog_strerror(enum rvn_catalog_err err) {
  switch (err) {
    case RVN_CATALOG_OK: return "success";
    case RVN_CATALOG_ERR_ARG: return "invalid argument";
    case RVN_CATALOG_ERR_IO: return "I/O error";
    case RVN_CATALOG_ERR_NOT_FOUND: return "file not found";
    case RVN_CATALOG_ERR_FORMAT: return "invalid catalog format";
    case RVN_CATALOG_ERR_LIMIT: return "catalog limit exceeded";
    case RVN_CATALOG_ERR_OOM: return "out of memory";
    default: return "unknown catalog error";
  }
}

void rvn_catalog_init(struct rvn_catalog *c) {
  if (c)
    *c = (struct rvn_catalog){0};
}

void rvn_catalog_free(struct rvn_catalog *c) {
  if (!c)
    return;
  free(c->types);
  free(c->locations);
  free(c->areas);
  free(c->exits);
  rvn_catalog_init(c);
}

static enum rvn_catalog_err catalog_vfs_error(enum rvn_vfs_err err) {
  switch (err) {
    case RVN_VFS_OK: return RVN_CATALOG_OK;
    case RVN_VFS_ERR_ARG: return RVN_CATALOG_ERR_ARG;
    case RVN_VFS_ERR_NOT_FOUND: return RVN_CATALOG_ERR_NOT_FOUND;
    case RVN_VFS_ERR_FORMAT:
    case RVN_VFS_ERR_UNSUPPORTED:
    case RVN_VFS_ERR_PATH:
    case RVN_VFS_ERR_AMBIGUOUS: return RVN_CATALOG_ERR_FORMAT;
    case RVN_VFS_ERR_LIMIT: return RVN_CATALOG_ERR_LIMIT;
    case RVN_VFS_ERR_OOM: return RVN_CATALOG_ERR_OOM;
    default: return RVN_CATALOG_ERR_IO;
  }
}

static const char *tok_text(const struct rvn_def *d, const struct rvn_def_node *node,
                            uint32_t i) {
  return rvn_def_tok_text(d, node->first_tok + i);
}

static int copy_name(const struct rvn_def *d, uint32_t i, char *dst, size_t size) {
  const struct rvn_def_tok *tok = &d->tokens[i];
  if ((tok->kind != RVN_DEF_TOK_STRING && tok->kind != RVN_DEF_TOK_IDENT) ||
      tok->text_len >= size)
    return 0;
  memcpy(dst, rvn_def_tok_text(d, i), (size_t)tok->text_len + 1u);
  return 1;
}

static int copy_imagery(const struct rvn_def *d, uint32_t i, char *dst, size_t size) {
  static const char prefix[] = "Imagery/";
  const size_t prefix_len = sizeof prefix - 1u;
  if (d->tokens[i].kind != RVN_DEF_TOK_STRING)
    return 0;
  const char *src = rvn_def_tok_text(d, i);
  src += strspn(src, "/\\");
  size_t len = strlen(src);
  if (!len || len >= size)
    return 0;
  for (size_t j = 0; j <= len; ++j)
    dst[j] = src[j] == '\\' ? '/' : src[j];

  char *subpath = dst;
  if (!ascii_incmp(dst, prefix, prefix_len))
    subpath += prefix_len;
  if (dst[len - 1u] == '/')
    return 0;
  for (const char *segment = subpath; *segment;) {
    size_t segment_len = strcspn(segment, "/");
    if (segment_len == 0 || (segment_len == 1 && segment[0] == '.') ||
        (segment_len == 2 && segment[0] == '.' && segment[1] == '.'))
      return 0;
    segment += segment_len;
    if (*segment)
      ++segment;
  }

  if (subpath == dst) {
    if (len + prefix_len >= size)
      return 0;
    memmove(dst + prefix_len, dst, len + 1u);
    memcpy(dst, prefix, prefix_len);
  }
  return 1;
}

static int parse_type_id(const struct rvn_def *d, uint32_t i, uint32_t *out) {
  const char *txt = rvn_def_tok_text(d, i);
  if (d->tokens[i].kind != RVN_DEF_TOK_NUMBER || *txt == '-')
    return 0;
  const char *digits = txt + (*txt == '+');
  int base = digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X') ? 16 : 10;
  char *end;
  errno = 0;
  unsigned long val = strtoul(txt, &end, base);
  if (errno || end == txt || *end || val > UINT32_MAX)
    return 0;
  *out = (uint32_t)val;
  return 1;
}

static int parse_int32(const struct rvn_def *d, uint32_t i, int32_t *out) {
  if (d->tokens[i].kind != RVN_DEF_TOK_NUMBER)
    return 0;
  const char *txt = rvn_def_tok_text(d, i);
  const char *digits = txt + (*txt == '+' || *txt == '-');
  int base = digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X') ? 16 : 10;
  char *end;
  errno = 0;
  long val = strtol(txt, &end, base);
  if (errno || end == txt || *end || val < INT32_MIN || val > INT32_MAX)
    return 0;
  *out = (int32_t)val;
  return 1;
}

static int punct_is(const struct rvn_def *d, uint32_t i, char ch) {
  const struct rvn_def_tok *tok = &d->tokens[i];
  return tok->kind == RVN_DEF_TOK_PUNCT && tok->text_len == 1 &&
         rvn_def_tok_text(d, i)[0] == ch;
}

static uint32_t entry_capacity(const struct rvn_def *d, uint32_t limit) {
  uint32_t nonroot = d->node_count - 1u;
  return nonroot < limit ? nonroot : limit;
}

static int compare_types(const void *lhs, const void *rhs) {
  const struct rvn_catalog_type *a = lhs;
  const struct rvn_catalog_type *b = rhs;
  return (a->type_id > b->type_id) - (a->type_id < b->type_id);
}

static enum rvn_catalog_err parse_types(const struct rvn_def *d,
                                        struct rvn_catalog *c) {
  uint32_t capacity = entry_capacity(d, RVN_CATALOG_MAX_TYPES);
  for (uint32_t i = d->nodes[0].first_child; i != UINT32_MAX;
       i = d->nodes[i].next_sibling) {
    const struct rvn_def_node *cls = &d->nodes[i];
    if (!cls->tok_count || d->tokens[cls->first_tok].kind != RVN_DEF_TOK_IDENT)
      return RVN_CATALOG_ERR_FORMAT;
    if (!ident_is(d, cls->first_tok, "CLASS"))
      continue;
    char class_name[sizeof c->types->class_name] = {0};
    if (cls->kind != RVN_DEF_NODE_BLOCK || cls->tok_count != 2 ||
        !copy_name(d, cls->first_tok + 1u, class_name, sizeof class_name))
      return RVN_CATALOG_ERR_FORMAT;

    for (uint32_t j = cls->first_child; j != UINT32_MAX; j = d->nodes[j].next_sibling) {
      const struct rvn_def_node *types = &d->nodes[j];
      if (!types->tok_count || d->tokens[types->first_tok].kind != RVN_DEF_TOK_IDENT)
        return RVN_CATALOG_ERR_FORMAT;
      if (!ident_is(d, types->first_tok, "TYPES"))
        continue;
      if (types->kind != RVN_DEF_NODE_BLOCK || types->tok_count != 1)
        return RVN_CATALOG_ERR_FORMAT;
      for (uint32_t k = types->first_child; k != UINT32_MAX; k = d->nodes[k].next_sibling) {
        const struct rvn_def_node *stmt = &d->nodes[k];
        if (stmt->kind != RVN_DEF_NODE_STMT || stmt->tok_count < 3)
          return RVN_CATALOG_ERR_FORMAT;
        if (c->type_count == capacity)
          return RVN_CATALOG_ERR_LIMIT;
        struct rvn_catalog_type e = {0};
        uint32_t tok = stmt->first_tok;
        if (!copy_name(d, tok, e.name, sizeof e.name) ||
            !copy_imagery(d, tok + 1u, e.imagery, sizeof e.imagery) ||
            !parse_type_id(d, tok + 2u, &e.type_id))
          return RVN_CATALOG_ERR_FORMAT;
        if (ascii_icmp(class_name, "TILE") == 0 && stmt->tok_count >= 19u &&
            punct_is(d, tok + 3u, '{')) {
          int32_t vals[8];
          uint32_t cur = tok + 4u;
          uint32_t end_tok = tok + stmt->tok_count;
          int ok = 1;
          for (unsigned n = 0; n < 8u; ++n) {
            if (cur >= end_tok || !parse_int32(d, cur, &vals[n])) {
              ok = 0;
              break;
            }
            ++cur;
            if (n < 7u) {
              if (cur >= end_tok || !punct_is(d, cur, ',')) {
                ok = 0;
                break;
              }
              ++cur;
            }
          }
          if (ok && cur < end_tok && punct_is(d, cur, '}')) {
            e.tile_flags = (uint32_t)vals[7];
            e.is_floor_tile = (e.tile_flags & 0xF0u) == 0u ? 1u : 0u;
          }
        }
        if (ascii_icmp(class_name, "TILE") == 0 && ascii_contains_ci(e.imagery, "hellmouth"))
          e.is_floor_tile = 1u;
        memcpy(e.class_name, class_name, sizeof e.class_name);
        if (!c->types) {
          c->types = malloc(capacity * sizeof *c->types);
          if (!c->types)
            return RVN_CATALOG_ERR_OOM;
        }
        c->types[c->type_count++] = e;
      }
    }
  }
  if (c->type_count == 0)
    return RVN_CATALOG_ERR_FORMAT;
  if (c->type_count > 1)
    qsort(c->types, c->type_count, sizeof *c->types, compare_types);
  for (uint32_t i = 1; i < c->type_count; ++i) {
    if (c->types[i - 1u].type_id == c->types[i].type_id)
      return RVN_CATALOG_ERR_FORMAT;
  }
  return RVN_CATALOG_OK;
}

static enum rvn_catalog_err parse_locations(const struct rvn_def *d,
                                            struct rvn_catalog *c) {
  uint32_t capacity = entry_capacity(d, RVN_CATALOG_MAX_LOCATIONS);
  for (uint32_t i = d->nodes[0].first_child; i != UINT32_MAX;
       i = d->nodes[i].next_sibling) {
    const struct rvn_def_node *stmt = &d->nodes[i];
    if (stmt->kind != RVN_DEF_NODE_STMT)
      return RVN_CATALOG_ERR_FORMAT;
    if (c->location_count == capacity)
      return RVN_CATALOG_ERR_LIMIT;
    struct rvn_catalog_location e = {0};
    uint32_t tok = stmt->first_tok;
    if ((stmt->tok_count != 8 && stmt->tok_count != 10) ||
        !copy_name(d, tok, e.name, sizeof e.name) ||
        !punct_is(d, tok + 1u, '(') || !parse_int32(d, tok + 2u, &e.x) ||
        !punct_is(d, tok + 3u, ',') || !parse_int32(d, tok + 4u, &e.y) ||
        !punct_is(d, tok + 5u, ',') || !parse_int32(d, tok + 6u, &e.z) ||
        !punct_is(d, tok + 7u, ')'))
      return RVN_CATALOG_ERR_FORMAT;
    if (stmt->tok_count == 10 &&
        (!ident_is(d, tok + 8u, "level") ||
         !parse_int32(d, tok + 9u, &e.level)))
      return RVN_CATALOG_ERR_FORMAT;
    if (!c->locations) {
      c->locations = malloc(capacity * sizeof *c->locations);
      if (!c->locations)
        return RVN_CATALOG_ERR_OOM;
    }
    c->locations[c->location_count++] = e;
  }
  return RVN_CATALOG_OK;
}

static int parse_values(const struct rvn_def *d, const struct rvn_def_node *stmt,
                        int32_t *values, uint32_t count) {
  uint32_t n = 0;
  int want_value = 1;
  for (uint32_t i = 1; i < stmt->tok_count; ++i) {
    uint32_t tok = stmt->first_tok + i;
    if (punct_is(d, tok, ',')) {
      if (want_value || i + 1u == stmt->tok_count)
        return 0;
      want_value = 1;
      continue;
    }
    if (!want_value || n == count || !parse_int32(d, tok, &values[n]))
      return 0;
    want_value = 0;
    ++n;
  }
  return n == count;
}

static int parse_u8(const struct rvn_def *d, uint32_t tok, uint8_t *out) {
  int32_t value;
  if (!parse_int32(d, tok, &value) || value < 0 || value > UINT8_MAX)
    return 0;
  *out = (uint8_t)value;
  return 1;
}

static int parse_light(const struct rvn_def *d, const struct rvn_def_node *stmt,
                       uint8_t *light) {
  return stmt->tok_count == 2 && parse_u8(d, stmt->first_tok + 1u, light);
}

static enum rvn_catalog_err parse_exits(const struct rvn_def *d,
                                        struct rvn_catalog *c) {
  uint32_t capacity = entry_capacity(d, RVN_CATALOG_MAX_EXITS);
  for (uint32_t i = d->nodes[0].first_child; i != UINT32_MAX;
       i = d->nodes[i].next_sibling) {
    const struct rvn_def_node *stmt = &d->nodes[i];
    if (stmt->kind != RVN_DEF_NODE_STMT || stmt->tok_count != 21)
      return RVN_CATALOG_ERR_FORMAT;
    if (c->exit_count == capacity)
      return RVN_CATALOG_ERR_LIMIT;

    struct rvn_catalog_exit e = {0};
    uint32_t tok = stmt->first_tok;
    if (!copy_name(d, tok, e.name, sizeof e.name) ||
        !punct_is(d, tok + 1u, '(') || !parse_int32(d, tok + 2u, &e.x) ||
        !punct_is(d, tok + 3u, ',') || !parse_int32(d, tok + 4u, &e.y) ||
        !punct_is(d, tok + 5u, ',') || !parse_int32(d, tok + 6u, &e.z) ||
        !punct_is(d, tok + 7u, ')') || !ident_is(d, tok + 8u, "LEVEL") ||
        !parse_int32(d, tok + 9u, &e.level) || e.level < 0 ||
        !ident_is(d, tok + 10u, "MAPINDEX") ||
        !parse_type_id(d, tok + 11u, &e.map_index) ||
        !ident_is(d, tok + 12u, "AMBIENT") ||
        !parse_u8(d, tok + 13u, &e.ambient) ||
        !punct_is(d, tok + 14u, '(') || !parse_u8(d, tok + 15u, &e.amb_r) ||
        !punct_is(d, tok + 16u, ',') || !parse_u8(d, tok + 17u, &e.amb_g) ||
        !punct_is(d, tok + 18u, ',') || !parse_u8(d, tok + 19u, &e.amb_b) ||
        !punct_is(d, tok + 20u, ')'))
      return RVN_CATALOG_ERR_FORMAT;
    if (!c->exits) {
      c->exits = malloc(capacity * sizeof *c->exits);
      if (!c->exits)
        return RVN_CATALOG_ERR_OOM;
    }
    c->exits[c->exit_count++] = e;
  }
  return RVN_CATALOG_OK;
}

static int parse_color(const struct rvn_def *d, const struct rvn_def_node *stmt,
                       uint8_t *r, uint8_t *g, uint8_t *b) {
  int32_t values[3];
  if (!parse_values(d, stmt, values, 3))
    return 0;
  for (size_t i = 0; i < 3; ++i) {
    if (values[i] < 0 || values[i] > UINT8_MAX)
      return 0;
  }
  *r = (uint8_t)values[0];
  *g = (uint8_t)values[1];
  *b = (uint8_t)values[2];
  return 1;
}

static int parse_area_prop(const struct rvn_def *d, const struct rvn_def_node *stmt,
                           struct rvn_catalog_area *e) {
  if (d->tokens[stmt->first_tok].kind != RVN_DEF_TOK_IDENT)
    return 0;
  const char *key = tok_text(d, stmt, 0);
  uint32_t arg = stmt->first_tok + 1u;
  if (!ascii_icmp(key, "LEVEL"))
    return stmt->tok_count == 2 && parse_int32(d, arg, &e->level);
  if (!ascii_icmp(key, "RECT")) {
    int32_t rect[4];
    if (!parse_values(d, stmt, rect, 4))
      return 0;
    e->rect_x1 = rect[0];
    e->rect_y1 = rect[1];
    e->rect_x2 = rect[2];
    e->rect_y2 = rect[3];
    e->has_rect = 1;
    return 1;
  }
  if (!ascii_icmp(key, "AMBLIGHT"))
    return parse_light(d, stmt, &e->amb_light);
  if (!ascii_icmp(key, "AMBCOLOR"))
    return parse_color(d, stmt, &e->amb_r, &e->amb_g, &e->amb_b);
  if (!ascii_icmp(key, "NIGHTAMBLIGHT"))
    return parse_light(d, stmt, &e->night_amb_light);
  if (!ascii_icmp(key, "NIGHTAMBCOLOR"))
    return parse_color(d, stmt, &e->night_amb_r, &e->night_amb_g, &e->night_amb_b);
  if (!ascii_icmp(key, "SCRIPT"))
    return stmt->tok_count == 2 && copy_name(d, arg, e->script, sizeof e->script);
  if (!ascii_icmp(key, "BGEFFECT"))
    return stmt->tok_count == 2 && copy_name(d, arg, e->bg_effect, sizeof e->bg_effect);
  return 1;
}

static enum rvn_catalog_err parse_areas(const struct rvn_def *d,
                                        struct rvn_catalog *c) {
  uint32_t capacity = entry_capacity(d, RVN_CATALOG_MAX_AREAS);
  for (uint32_t i = d->nodes[0].first_child; i != UINT32_MAX;
       i = d->nodes[i].next_sibling) {
    const struct rvn_def_node *area = &d->nodes[i];
    if (area->kind != RVN_DEF_NODE_BLOCK || area->tok_count != 2 ||
        !ident_is(d, area->first_tok, "AREA"))
      return RVN_CATALOG_ERR_FORMAT;
    if (c->area_count == capacity)
      return RVN_CATALOG_ERR_LIMIT;
    struct rvn_catalog_area e = {0};
    if (!copy_name(d, area->first_tok + 1u, e.name, sizeof e.name))
      return RVN_CATALOG_ERR_FORMAT;
    for (uint32_t j = area->first_child; j != UINT32_MAX; j = d->nodes[j].next_sibling) {
      const struct rvn_def_node *child = &d->nodes[j];
      if (child->kind != RVN_DEF_NODE_STMT || !child->tok_count ||
          !parse_area_prop(d, child, &e))
        return RVN_CATALOG_ERR_FORMAT;
    }
    if (!c->areas) {
      c->areas = malloc(capacity * sizeof *c->areas);
      if (!c->areas)
        return RVN_CATALOG_ERR_OOM;
    }
    c->areas[c->area_count++] = e;
  }
  return RVN_CATALOG_OK;
}

static enum rvn_catalog_err load_def(
    const struct rvn_vfs *vfs, const char *path, int optional,
    enum rvn_catalog_err (*parse)(const struct rvn_def *, struct rvn_catalog *),
    struct rvn_catalog *c) {
  uint8_t *buf;
  size_t len;
  enum rvn_vfs_err verr = rvn_vfs_read(vfs, path, RVN_DEF_MAX_BYTES, &buf, &len);
  if (optional && verr == RVN_VFS_ERR_NOT_FOUND)
    return RVN_CATALOG_OK;
  if (verr != RVN_VFS_OK)
    return catalog_vfs_error(verr);

  struct rvn_def def = {0};
  enum rvn_def_err derr = rvn_def_parse(buf, len, RVN_DEF_F_EOL_QUOTES, &def);
  free(buf);
  switch (derr) {
    case RVN_DEF_OK: {
      enum rvn_catalog_err err = parse(&def, c);
      rvn_def_free(&def);
      return err;
    }
    case RVN_DEF_ERR_LIMIT: return RVN_CATALOG_ERR_LIMIT;
    case RVN_DEF_ERR_OOM: return RVN_CATALOG_ERR_OOM;
    default: return RVN_CATALOG_ERR_FORMAT;
  }
}

static enum rvn_catalog_err load_module_defs(const struct rvn_vfs *module_vfs,
                                             struct rvn_catalog *c) {
  enum rvn_catalog_err err = load_def(module_vfs, "location.def", 1, parse_locations, c);
  if (err == RVN_CATALOG_OK)
    err = load_def(module_vfs, "area.def", 1, parse_areas, c);
  if (err == RVN_CATALOG_OK)
    err = load_def(module_vfs, "exit.def", 1, parse_exits, c);
  return err;
}

enum rvn_catalog_err rvn_catalog_load_vfs(const struct rvn_vfs *imagery_vfs,
                                         const struct rvn_vfs *module_vfs,
                                         struct rvn_catalog *out) {
  if (!imagery_vfs || !out)
    return RVN_CATALOG_ERR_ARG;

  struct rvn_catalog tmp = {0};
  enum rvn_catalog_err err = load_def(imagery_vfs, "class.def", 0, parse_types, &tmp);
  if (err == RVN_CATALOG_OK && module_vfs)
    err = load_module_defs(module_vfs, &tmp);
  if (err == RVN_CATALOG_OK) {
    rvn_catalog_free(out);
    *out = tmp;
  } else {
    rvn_catalog_free(&tmp);
  }
  return err;
}

enum rvn_catalog_err rvn_catalog_load_module_vfs(const struct rvn_vfs *module_vfs,
                                                 struct rvn_catalog *out) {
  if (!module_vfs || !out)
    return RVN_CATALOG_ERR_ARG;

  struct rvn_catalog tmp = {0};
  enum rvn_catalog_err err = load_module_defs(module_vfs, &tmp);
  if (err == RVN_CATALOG_OK) {
    rvn_catalog_free(out);
    *out = tmp;
  } else {
    rvn_catalog_free(&tmp);
  }
  return err;
}

static enum rvn_vfs_err mount_and_select_imagery(struct rvn_vfs *vfs,
                                                 const char *data_dir) {
  enum rvn_vfs_err err = rvn_vfs_mount_zip_under(vfs, data_dir, "imagery.rvi");
  if (err == RVN_VFS_OK) {
    struct rvn_vfs_entry_info info;
    err = rvn_vfs_stat(vfs, "class.def", &info);
    if (err != RVN_VFS_ERR_NOT_FOUND)
      return err;
    rvn_vfs_destroy(vfs);
    rvn_vfs_init(vfs);
  }
  if (err != RVN_VFS_ERR_NOT_FOUND)
    return err;
  return rvn_vfs_mount_dir(vfs, data_dir);
}

static enum rvn_vfs_err mount_and_select_module(struct rvn_vfs *vfs,
                                                const char *data_dir) {
  enum rvn_vfs_err err = rvn_vfs_mount_zip_under(vfs, data_dir, "Modules/Ahkuilon.rvm");
  if (err == RVN_VFS_ERR_NOT_FOUND)
    err = rvn_vfs_mount_dir_under(vfs, data_dir, "Modules/Demo");
  if (err == RVN_VFS_ERR_NOT_FOUND)
    err = rvn_vfs_mount_dir(vfs, data_dir);
  return err;
}

enum rvn_catalog_err rvn_catalog_load_dir(const char *data_dir,
                                         struct rvn_catalog *out) {
  if (!data_dir || !*data_dir || !out)
    return RVN_CATALOG_ERR_ARG;

  struct rvn_vfs *ivfs = malloc(sizeof *ivfs);
  struct rvn_vfs *mvfs = malloc(sizeof *mvfs);
  if (!ivfs || !mvfs) {
    free(ivfs);
    free(mvfs);
    return RVN_CATALOG_ERR_OOM;
  }
  rvn_vfs_init(ivfs);
  rvn_vfs_init(mvfs);

  enum rvn_vfs_err verr = mount_and_select_imagery(ivfs, data_dir);
  if (verr == RVN_VFS_OK)
    verr = mount_and_select_module(mvfs, data_dir);
  enum rvn_catalog_err err = verr == RVN_VFS_OK
                              ? rvn_catalog_load_vfs(ivfs, mvfs, out)
                              : catalog_vfs_error(verr);
  rvn_vfs_destroy(mvfs);
  rvn_vfs_destroy(ivfs);
  free(mvfs);
  free(ivfs);
  return err;
}

const struct rvn_catalog_type *rvn_catalog_find_type(const struct rvn_catalog *c,
                                                     uint32_t type_id) {
  if (!c || !c->types || c->type_count > RVN_CATALOG_MAX_TYPES)
    return NULL;
  uint32_t lo = 0, hi = c->type_count;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2u;
    const struct rvn_catalog_type *e = &c->types[mid];
    if (type_id < e->type_id)
      hi = mid;
    else if (type_id > e->type_id)
      lo = mid + 1u;
    else
      return e;
  }
  return NULL;
}

const struct rvn_catalog_location *rvn_catalog_find_location(
    const struct rvn_catalog *c, const char *name) {
  if (!c || !c->locations || !name || c->location_count > RVN_CATALOG_MAX_LOCATIONS)
    return NULL;
  for (uint32_t i = 0; i < c->location_count; ++i) {
    if (memchr(c->locations[i].name, '\0', sizeof c->locations[i].name) != NULL &&
        !ascii_icmp(c->locations[i].name, name))
      return &c->locations[i];
  }
  return NULL;
}

static int between(int32_t value, int32_t a, int32_t b) {
  return a <= b ? value >= a && value <= b : value >= b && value <= a;
}

const struct rvn_catalog_area *rvn_catalog_find_area(const struct rvn_catalog *c,
                                                     int32_t level, int32_t x, int32_t y) {
  if (!c || !c->areas || c->area_count > RVN_CATALOG_MAX_AREAS)
    return NULL;
  for (uint32_t i = 0; i < c->area_count; ++i) {
    const struct rvn_catalog_area *e = &c->areas[i];
    if (e->level == level && e->has_rect &&
        between(x, e->rect_x1, e->rect_x2) && between(y, e->rect_y1, e->rect_y2))
      return e;
  }
  for (uint32_t i = 0; i < c->area_count; ++i) {
    if (c->areas[i].level == level && !c->areas[i].has_rect)
      return &c->areas[i];
  }
  return NULL;
}

/* Include the NUL separator and omit unused bytes of each string field. */
static int hash_string(struct rvn_hash *hash, const char *str, size_t size) {
  const char *end = memchr(str, '\0', size);
  if (!end)
    return 0;
  rvn_hash_bytes(hash, str, (size_t)(end - str) + 1u);
  return 1;
}

const struct rvn_catalog_exit *rvn_catalog_find_exit(
    const struct rvn_catalog *c, const char *name) {
  if (!c || !c->exits || !name || c->exit_count > RVN_CATALOG_MAX_EXITS)
    return NULL;
  for (uint32_t i = 0; i < c->exit_count; ++i) {
    const struct rvn_catalog_exit *e = &c->exits[i];
    if (memchr(e->name, '\0', sizeof e->name) != NULL && !ascii_icmp(e->name, name))
      return e;
  }
  return NULL;
}

uint64_t rvn_catalog_hash(const struct rvn_catalog *c) {
  if (!c || (c->type_count && !c->types) || (c->location_count && !c->locations) ||
      (c->area_count && !c->areas) || (c->exit_count && !c->exits) ||
      c->type_count > RVN_CATALOG_MAX_TYPES || c->location_count > RVN_CATALOG_MAX_LOCATIONS ||
      c->area_count > RVN_CATALOG_MAX_AREAS || c->exit_count > RVN_CATALOG_MAX_EXITS)
    return 0;

  struct rvn_hash hash;
  rvn_hash_init(&hash);
  rvn_hash_u32(&hash, c->type_count);
  rvn_hash_u32(&hash, c->location_count);
  rvn_hash_u32(&hash, c->area_count);
  for (uint32_t i = 0; i < c->type_count; ++i) {
    const struct rvn_catalog_type *e = &c->types[i];
    rvn_hash_u32(&hash, e->type_id);
    if (!hash_string(&hash, e->class_name, sizeof e->class_name) ||
        !hash_string(&hash, e->name, sizeof e->name) ||
        !hash_string(&hash, e->imagery, sizeof e->imagery))
      return 0;
  }
  for (uint32_t i = 0; i < c->location_count; ++i) {
    const struct rvn_catalog_location *e = &c->locations[i];
    if (!hash_string(&hash, e->name, sizeof e->name))
      return 0;
    rvn_hash_u32(&hash, (uint32_t)e->x);
    rvn_hash_u32(&hash, (uint32_t)e->y);
    rvn_hash_u32(&hash, (uint32_t)e->z);
    rvn_hash_u32(&hash, (uint32_t)e->level);
  }
  for (uint32_t i = 0; i < c->area_count; ++i) {
    const struct rvn_catalog_area *e = &c->areas[i];
    if (!hash_string(&hash, e->name, sizeof e->name) ||
        !hash_string(&hash, e->script, sizeof e->script))
      return 0;
    rvn_hash_u32(&hash, (uint32_t)e->level);
    rvn_hash_u32(&hash, (uint32_t)e->rect_x1);
    rvn_hash_u32(&hash, (uint32_t)e->rect_y1);
    rvn_hash_u32(&hash, (uint32_t)e->rect_x2);
    rvn_hash_u32(&hash, (uint32_t)e->rect_y2);
    const uint8_t flags[] = {
      e->has_rect, e->amb_light, e->amb_r, e->amb_g, e->amb_b,
      e->night_amb_light, e->night_amb_r, e->night_amb_g, e->night_amb_b
    };
    rvn_hash_bytes(&hash, flags, sizeof flags);
    /* Preserve legacy digests when the optional effect is absent. */
    if (e->bg_effect[0]) {
      rvn_hash_u32(&hash, 0x42474546u);
      if (!hash_string(&hash, e->bg_effect, sizeof e->bg_effect))
        return 0;
    }
  }
  if (c->exit_count > 0) {
    rvn_hash_u32(&hash, 0x45584954u);
    rvn_hash_u32(&hash, c->exit_count);
    for (uint32_t i = 0; i < c->exit_count; ++i) {
      const struct rvn_catalog_exit *e = &c->exits[i];
      if (!hash_string(&hash, e->name, sizeof e->name))
        return 0;
      rvn_hash_u32(&hash, (uint32_t)e->x);
      rvn_hash_u32(&hash, (uint32_t)e->y);
      rvn_hash_u32(&hash, (uint32_t)e->z);
      rvn_hash_u32(&hash, (uint32_t)e->level);
      rvn_hash_u32(&hash, e->map_index);
      const uint8_t ambient[] = {e->ambient, e->amb_r, e->amb_g, e->amb_b};
      rvn_hash_bytes(&hash, ambient, sizeof ambient);
    }
  }
  return rvn_hash_digest(&hash);
}
