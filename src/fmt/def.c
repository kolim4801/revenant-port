/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "fmt/def.h"
#include "core/core.h"

#include <stdlib.h>
#include <string.h>

struct def_frame {
  uint32_t block;
  uint32_t tail_child;
};

struct def_parser {
  struct rvn_def *def;
  struct def_frame *stack;
  size_t tok_cap, node_cap, arena_cap;
  uint32_t depth, stmt_start;
  uint8_t header_ready;
};

const char *rvn_def_strerror(enum rvn_def_err err)
{
  static const char *const messages[] = {
    "success", "invalid argument", "invalid DEF format",
    "limit exceeded", "out of memory"
  };
  return (unsigned)err < sizeof messages / sizeof *messages
    ? messages[err] : "unknown DEF error";
}

void rvn_def_init(struct rvn_def *d)
{
  if (d) *d = (struct rvn_def){0};
}

void rvn_def_free(struct rvn_def *d)
{
  if (!d) return;
  free(d->tokens);
  free(d->nodes);
  free(d->arena);
  rvn_def_init(d);
}

static uint8_t ascii_lower(uint8_t c)
{
  return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static int eq_ci(const char *a, const char *b)
{
  if (!a || !b) return 0;
  while (*a && ascii_lower((uint8_t)*a) == ascii_lower((uint8_t)*b)) {
    ++a;
    ++b;
  }
  return *a == *b;
}

static int digit(uint8_t c)
{
  return c >= '0' && c <= '9';
}

static int ident_start(uint8_t c)
{
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static int hex_digit(uint8_t c)
{
  return digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static enum rvn_def_err reserve(void *old, size_t *cap, size_t need,
                               size_t limit, size_t item_size, void **result)
{
  *result = old;
  if (limit > SIZE_MAX / item_size) limit = SIZE_MAX / item_size;
  if (need > limit) return RVN_DEF_ERR_LIMIT;
  if (need <= *cap) return RVN_DEF_OK;

  size_t next = *cap ? *cap : 16u;
  if (next > limit) next = limit;
  while (next < need)
    next = next > limit / 2u ? limit : next * 2u;
  void *items = realloc(old, next * item_size);
  if (!items) return RVN_DEF_ERR_OOM;
  *result = items;
  *cap = next;
  return RVN_DEF_OK;
}

static enum rvn_def_err append_node(struct def_parser *p,
                                    enum rvn_def_node_kind kind,
                                    uint32_t end, uint32_t line)
{
  struct rvn_def *d = p->def;
  void *nodes;
  enum rvn_def_err err = reserve(d->nodes, &p->node_cap, d->node_count + 1u,
                                RVN_DEF_MAX_NODES, sizeof *d->nodes, &nodes);
  if (err) return err;
  d->nodes = nodes;

  uint32_t idx = d->node_count++;
  struct def_frame *frame = &p->stack[p->depth];
  uint32_t parent = idx ? frame->block : UINT32_MAX;
  uint32_t count = end - p->stmt_start;
  d->nodes[idx] = (struct rvn_def_node){
    .kind = kind, .first_tok = p->stmt_start, .tok_count = count,
    .parent = parent, .first_child = UINT32_MAX, .next_sibling = UINT32_MAX,
    .line = count ? d->tokens[p->stmt_start].line : line
  };
  if (idx) {
    if (frame->tail_child == UINT32_MAX)
      d->nodes[parent].first_child = idx;
    else
      d->nodes[frame->tail_child].next_sibling = idx;
    frame->tail_child = idx;
  }
  return RVN_DEF_OK;
}

static enum rvn_def_err parse_line(struct def_parser *p, uint32_t line_first,
                                   uint32_t line_end)
{
  if (line_first == line_end) {
    p->header_ready = 0u;
    return RVN_DEF_OK;
  }
  struct rvn_def *d = p->def;
  p->stmt_start = line_first;
  if (d->tokens[line_first].kind == RVN_DEF_TOK_DIRECTIVE) {
    if (line_end - line_first < 3u ||
        d->tokens[line_first + 1u].kind != RVN_DEF_TOK_IDENT)
      return RVN_DEF_ERR_FORMAT;
    enum rvn_def_err err = append_node(p, RVN_DEF_NODE_STMT, line_end, 0);
    p->header_ready = 0u;
    p->stmt_start = line_end;
    return err;
  }

  for (uint32_t i = line_first; i < line_end; ++i) {
    const struct rvn_def_tok *tok = &d->tokens[i];
    if (tok->kind != RVN_DEF_TOK_IDENT) continue;

    int prev_dot = (i >= p->stmt_start + 2u &&
                    d->tokens[i - 2u].kind == RVN_DEF_TOK_IDENT &&
                    d->tokens[i - 1u].kind == RVN_DEF_TOK_PUNCT &&
                    d->arena[d->tokens[i - 1u].text_off] == '.');
    int next_dot = (i + 2u < line_end &&
                    d->tokens[i + 1u].kind == RVN_DEF_TOK_PUNCT &&
                    d->arena[d->tokens[i + 1u].text_off] == '.' &&
                    d->tokens[i + 2u].kind == RVN_DEF_TOK_IDENT);
    if (prev_dot || next_dot) continue;

    const char *text = d->arena + tok->text_off;
    if (eq_ci(text, "BEGIN")) {
      if (p->depth >= RVN_DEF_MAX_DEPTH) return RVN_DEF_ERR_LIMIT;
      struct def_frame *frame = &p->stack[p->depth];
      uint32_t child = frame->tail_child;
      if (p->stmt_start == i && p->header_ready && child != UINT32_MAX &&
          d->nodes[child].kind == RVN_DEF_NODE_STMT) {
        d->nodes[child].kind = RVN_DEF_NODE_BLOCK;
      } else {
        enum rvn_def_err err = append_node(p, RVN_DEF_NODE_BLOCK, i, tok->line);
        if (err) return err;
        child = frame->tail_child;
      }
      p->stack[++p->depth] = (struct def_frame){child, UINT32_MAX};
      if (p->depth > d->max_depth) d->max_depth = p->depth;
    } else if (eq_ci(text, "END")) {
      if (p->stmt_start < i) {
        enum rvn_def_err err = append_node(p, RVN_DEF_NODE_STMT, i, 0);
        if (err) return err;
      }
      if (!p->depth) return RVN_DEF_ERR_FORMAT;
      --p->depth;
    } else {
      continue;
    }
    p->header_ready = 0u;
    p->stmt_start = i + 1u;
  }
  if (p->stmt_start < line_end) {
    enum rvn_def_err err = append_node(p, RVN_DEF_NODE_STMT, line_end, 0);
    if (err) return err;
    p->header_ready = 1u;
    p->stmt_start = line_end;
  }
  return RVN_DEF_OK;
}

static enum rvn_def_err append_token(struct def_parser *p,
                                     enum rvn_def_tok_kind kind,
                                     const uint8_t *text, size_t len,
                                     uint32_t line, uint32_t col)
{
  struct rvn_def *d = p->def;
  void *tokens, *arena;
  enum rvn_def_err err = reserve(d->tokens, &p->tok_cap, d->tok_count + 1u,
                                RVN_DEF_MAX_TOKENS, sizeof *d->tokens, &tokens);
  if (err) return err;
  d->tokens = tokens;

  size_t off = d->arena_len;
  size_t limit = SIZE_MAX < UINT32_MAX ? SIZE_MAX : UINT32_MAX;
  if (len >= limit - off) return RVN_DEF_ERR_LIMIT;
  err = reserve(d->arena, &p->arena_cap, off + len + 1u, limit, 1, &arena);
  if (err) return err;
  d->arena = arena;

  memcpy(d->arena + off, text, len);
  d->arena_len += len;
  d->arena[d->arena_len++] = '\0';

  uint32_t idx = d->tok_count++;
  d->tokens[idx] = (struct rvn_def_tok){
    kind, (uint32_t)off, (uint32_t)len, line, col
  };
  return RVN_DEF_OK;
}

static size_t number_end(const uint8_t *b, size_t len, size_t pos)
{
  if (b[pos] == '+' || b[pos] == '-') ++pos;
  if (len - pos >= 2u && b[pos] == '0' &&
      (b[pos + 1u] == 'x' || b[pos + 1u] == 'X')) {
    pos += 2u;
    if (pos == len || !hex_digit(b[pos])) return 0;
    while (pos < len && hex_digit(b[pos])) ++pos;
  } else {
    while (pos < len && digit(b[pos])) ++pos;
    if (pos + 1u < len && b[pos] == '.' && digit(b[pos + 1u])) {
      ++pos;
      while (pos < len && digit(b[pos])) ++pos;
    }
  }
  return pos;
}

static enum rvn_def_err lex_quote(struct def_parser *p, const uint8_t *b,
                                  size_t len, size_t *pos, uint32_t flags,
                                  uint32_t line, uint32_t col)
{
  size_t start = ++*pos;
  while (*pos < len) {
    size_t end = *pos;
    uint8_t c = b[*pos];
    if (c == '"') {
      ++*pos;
      return append_token(p, RVN_DEF_TOK_STRING, b + start, end - start,
                          line, col);
    }
    if (c == '\r' || c == '\n') {
      if (!(flags & RVN_DEF_F_EOL_QUOTES)) return RVN_DEF_ERR_FORMAT;
      ++p->def->eol_quote_recoveries;
      return append_token(p, RVN_DEF_TOK_STRING, b + start, end - start,
                          line, col);
    } else if (!c) {
      return RVN_DEF_ERR_FORMAT;
    }
    ++*pos;
  }
  return RVN_DEF_ERR_FORMAT;
}

static int is_punct(uint8_t c)
{
  return c != 0 && strchr("#%&()+,-./:<=>\\^{|}~", c) != NULL;
}

static enum rvn_def_err lex(struct def_parser *p, const uint8_t *b,
                            size_t len, uint32_t flags)
{
  struct rvn_def *d = p->def;
  size_t pos = 0, line_start = 0;
  uint32_t line_first = 0;
  int block_comment = 0;
  d->line_count = 1;
  while (pos < len) {
    uint8_t c = b[pos];
    if (!c) return RVN_DEF_ERR_FORMAT;
    if (c == '\r' || c == '\n') {
      enum rvn_def_err err = parse_line(p, line_first, d->tok_count);
      if (err) return err;
      line_first = d->tok_count;
      ++d->line_count;
      if (c == '\r' && pos + 1u < len && b[pos + 1u] == '\n') ++pos;
      line_start = ++pos;
      continue;
    }
    if (block_comment) {
      if (c == '*' && pos + 1u < len && b[pos + 1u] == '/') {
        block_comment = 0;
        pos += 2u;
      } else {
        ++pos;
      }
      continue;
    }
    if (c == ' ' || c == '\t') {
      ++pos;
      continue;
    }
    if (c < 0x20) return RVN_DEF_ERR_FORMAT;
    if (c == '/' && pos + 1u < len) {
      if (b[pos + 1u] == '/') {
        pos += 2u;
        while (pos < len && b[pos] != '\r' && b[pos] != '\n') {
          if (!b[pos++]) return RVN_DEF_ERR_FORMAT;
        }
        continue;
      }
      if (b[pos + 1u] == '*') {
        block_comment = 1;
        pos += 2u;
        continue;
      }
    }

    if ((flags & RVN_DEF_F_LINE_CONT) && c == '\\') {
      size_t end = pos + 1u;
      while (end < len && (b[end] == ' ' || b[end] == '\t')) ++end;
      if (end + 1u < len && b[end] == '/' && b[end + 1u] == '/') {
        end += 2u;
        while (end < len && b[end] != '\r' && b[end] != '\n') {
          if (!b[end++]) return RVN_DEF_ERR_FORMAT;
        }
      }
      if (end < len && (b[end] == '\r' || b[end] == '\n')) {
        ++d->line_count;
        if (b[end] == '\r' && end + 1u < len && b[end + 1u] == '\n') ++end;
        pos = line_start = end + 1u;
        continue;
      }
    }

    size_t start = pos;
    uint32_t col = (uint32_t)(start - line_start + 1u);
    if (c == '"') {
      enum rvn_def_err err = lex_quote(p, b, len, &pos, flags, d->line_count, col);
      if (err) return err;
      continue;
    }

    enum rvn_def_tok_kind kind = RVN_DEF_TOK_PUNCT;
    ++pos;
    if (c == '#' && pos < len && ident_start(b[pos])) {
      do {
        ++pos;
      } while (pos < len && (ident_start(b[pos]) || digit(b[pos]) || b[pos] == '-'));
      if (d->tok_count != line_first || pos - start != 7u)
        return RVN_DEF_ERR_FORMAT;
      for (size_t i = 1u; i < 7u; ++i) {
        if (ascii_lower(b[start + i]) != "#define"[i])
          return RVN_DEF_ERR_FORMAT;
      }
      if (pos < len && b[pos] != ' ' && b[pos] != '\t' && b[pos] != '\r' &&
          b[pos] != '\n' &&
          !(b[pos] == '/' && pos + 1u < len &&
            (b[pos + 1u] == '/' || b[pos + 1u] == '*')))
        return RVN_DEF_ERR_FORMAT;
      kind = RVN_DEF_TOK_DIRECTIVE;
    } else if (digit(c) || (c == '.' && pos < len && digit(b[pos])) ||
               ((c == '-' || c == '+') && pos < len &&
               (digit(b[pos]) || (b[pos] == '.' && pos + 1u < len &&
                                  digit(b[pos + 1u]))))) {
      kind = RVN_DEF_TOK_NUMBER;
      pos = number_end(b, len, start);
      if (!pos) return RVN_DEF_ERR_FORMAT;
    } else if (ident_start(c)) {
      kind = RVN_DEF_TOK_IDENT;
      while (pos < len && (ident_start(b[pos]) || digit(b[pos]) || b[pos] == '-'))
        ++pos;
    } else if (!is_punct(c)) {
      return RVN_DEF_ERR_FORMAT;
    }
    enum rvn_def_err err = append_token(p, kind, b + start, pos - start,
                                       d->line_count, col);
    if (err) return err;
  }
  if (block_comment) return RVN_DEF_ERR_FORMAT;
  if (line_first < d->tok_count) {
    enum rvn_def_err err = parse_line(p, line_first, d->tok_count);
    if (err) return err;
  }
  return p->depth ? RVN_DEF_ERR_FORMAT : RVN_DEF_OK;
}

enum rvn_def_err rvn_def_parse(const uint8_t *buf, size_t len, uint32_t flags,
                              struct rvn_def *out)
{
  if (!buf || !out) return RVN_DEF_ERR_ARG;
  if (len > RVN_DEF_MAX_BYTES) return RVN_DEF_ERR_LIMIT;
  if (flags & ~(RVN_DEF_F_EOL_QUOTES | RVN_DEF_F_LINE_CONT)) return RVN_DEF_ERR_ARG;

  struct rvn_def tmp = {0};
  struct def_parser p = {.def = &tmp};
  p.stack = malloc((RVN_DEF_MAX_DEPTH + 1u) * sizeof *p.stack);
  if (!p.stack) return RVN_DEF_ERR_OOM;
  p.stack[0] = (struct def_frame){0, UINT32_MAX};

  enum rvn_def_err err = append_node(&p, RVN_DEF_NODE_BLOCK, 0, 1);
  if (!err) err = lex(&p, buf, len, flags);
  free(p.stack);
  if (err) {
    rvn_def_free(&tmp);
    return err;
  }
  rvn_def_free(out);
  *out = tmp;
  return RVN_DEF_OK;
}

uint64_t rvn_def_hash(const struct rvn_def *d)
{
  if (!d || (d->tok_count && !d->tokens) || (d->node_count && !d->nodes) ||
      (d->arena_len && !d->arena)) return 0;
  struct rvn_hash h;
  rvn_hash_init(&h);
  rvn_hash_u32(&h, d->tok_count);
  rvn_hash_u32(&h, d->node_count);
  rvn_hash_u32(&h, d->max_depth);
  rvn_hash_u32(&h, d->line_count);
  rvn_hash_u32(&h, d->eol_quote_recoveries);
  for (uint32_t i = 0; i < d->tok_count; ++i) {
    const struct rvn_def_tok *t = &d->tokens[i];
    rvn_hash_u32(&h, t->kind);
    rvn_hash_u32(&h, t->text_off);
    rvn_hash_u32(&h, t->text_len);
    rvn_hash_u32(&h, t->line);
    rvn_hash_u32(&h, t->col);
  }
  for (uint32_t i = 0; i < d->node_count; ++i) {
    const struct rvn_def_node *n = &d->nodes[i];
    rvn_hash_u32(&h, n->kind);
    rvn_hash_u32(&h, n->first_tok);
    rvn_hash_u32(&h, n->tok_count);
    rvn_hash_u32(&h, n->parent);
    rvn_hash_u32(&h, n->first_child);
    rvn_hash_u32(&h, n->next_sibling);
    rvn_hash_u32(&h, n->line);
  }
  rvn_hash_bytes(&h, d->arena, d->arena_len);
  return rvn_hash_digest(&h);
}

const char *rvn_def_tok_text(const struct rvn_def *d, uint32_t tok_idx)
{
  return d && d->tokens && d->arena && tok_idx < d->tok_count
    ? d->arena + d->tokens[tok_idx].text_off : NULL;
}

uint32_t rvn_def_find_block(const struct rvn_def *d, uint32_t parent_node,
                            const char *keyword, const char *name_opt)
{
  if (!d || !d->nodes || !d->tokens || parent_node >= d->node_count || !keyword)
    return UINT32_MAX;
  uint32_t i = d->nodes[parent_node].first_child;
  for (uint32_t visited = 0; visited < d->node_count && i < d->node_count;
       ++visited, i = d->nodes[i].next_sibling) {
    const struct rvn_def_node *n = &d->nodes[i];
    if (n->kind == RVN_DEF_NODE_BLOCK && n->tok_count && n->first_tok < d->tok_count &&
        d->tokens[n->first_tok].kind == RVN_DEF_TOK_IDENT &&
        eq_ci(rvn_def_tok_text(d, n->first_tok), keyword) &&
        (!name_opt || (n->tok_count >= 2u && n->first_tok + 1u < d->tok_count &&
                       (d->tokens[n->first_tok + 1u].kind == RVN_DEF_TOK_IDENT ||
                        d->tokens[n->first_tok + 1u].kind == RVN_DEF_TOK_STRING) &&
                       eq_ci(rvn_def_tok_text(d, n->first_tok + 1u), name_opt))))
      return i;
  }
  return UINT32_MAX;
}

uint32_t rvn_def_find_prop(const struct rvn_def *d, uint32_t block_node, const char *key)
{
  if (!d || !d->nodes || !d->tokens || block_node >= d->node_count || !key)
    return UINT32_MAX;
  uint32_t i = d->nodes[block_node].first_child;
  for (uint32_t visited = 0; visited < d->node_count && i < d->node_count;
       ++visited, i = d->nodes[i].next_sibling) {
    const struct rvn_def_node *n = &d->nodes[i];
    if (n->kind == RVN_DEF_NODE_STMT && n->tok_count && n->first_tok < d->tok_count &&
        d->tokens[n->first_tok].kind == RVN_DEF_TOK_IDENT &&
        eq_ci(rvn_def_tok_text(d, n->first_tok), key))
      return i;
  }
  return UINT32_MAX;
}
