/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_FMT_DEF_H
#define RVN_FMT_DEF_H

#include <stddef.h>
#include <stdint.h>

#define RVN_DEF_MAX_BYTES (4u * 1024u * 1024u)
#define RVN_DEF_MAX_TOKENS 262144u
#define RVN_DEF_MAX_NODES 65536u
#define RVN_DEF_MAX_DEPTH 32u

/* Recover unclosed quotes at CR or LF and count them. Otherwise report a format error. */
#define RVN_DEF_F_EOL_QUOTES 1u
/* Fold backslash, optional spaces/tabs and // comment, and CR/LF/CRLF
 * into a single logical statement line. */
#define RVN_DEF_F_LINE_CONT 2u

enum rvn_def_err {
    RVN_DEF_OK = 0,
    RVN_DEF_ERR_ARG,
    RVN_DEF_ERR_FORMAT,
    RVN_DEF_ERR_LIMIT,
    RVN_DEF_ERR_OOM
};

enum rvn_def_tok_kind {
    RVN_DEF_TOK_IDENT = 0,
    RVN_DEF_TOK_NUMBER,
    RVN_DEF_TOK_STRING,
    RVN_DEF_TOK_DIRECTIVE,
    RVN_DEF_TOK_PUNCT
};

enum rvn_def_node_kind {
    RVN_DEF_NODE_BLOCK = 0,
    RVN_DEF_NODE_STMT
};

struct rvn_def_tok {
    enum rvn_def_tok_kind kind;
    uint32_t text_off;
    uint32_t text_len;
    uint32_t line;
    uint32_t col;
};

struct rvn_def_node {
    enum rvn_def_node_kind kind;
    uint32_t first_tok;
    uint32_t tok_count;
    uint32_t parent;
    uint32_t first_child;
    uint32_t next_sibling;
    uint32_t line;
};

struct rvn_def {
    uint32_t tok_count, node_count, max_depth, line_count, eol_quote_recoveries;
    struct rvn_def_tok *tokens;
    struct rvn_def_node *nodes;
    char *arena; /* Packed NUL-terminated decoded text for every token. */
    size_t arena_len;
};

const char *rvn_def_strerror(enum rvn_def_err err);
void rvn_def_init(struct rvn_def *d);
void rvn_def_free(struct rvn_def *d);
/* Initialize out before first use. Success replaces its owned data. */
enum rvn_def_err rvn_def_parse(const uint8_t *buf, size_t len, uint32_t flags,
                              struct rvn_def *out);
uint64_t rvn_def_hash(const struct rvn_def *d);
/* Returns NULL if the token index is invalid. */
const char *rvn_def_tok_text(const struct rvn_def *d, uint32_t tok_idx);
/* Both lookup functions return UINT32_MAX if no match is found. */
uint32_t rvn_def_find_block(const struct rvn_def *d, uint32_t parent_node,
                            const char *keyword, const char *name_opt);
uint32_t rvn_def_find_prop(const struct rvn_def *d, uint32_t block_node, const char *key);

#endif /* RVN_FMT_DEF_H */
