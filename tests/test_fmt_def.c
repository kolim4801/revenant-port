#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "fmt/def.h"
#include "vfs/vfs.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
    exit(EXIT_FAILURE); \
} } while (0)
#define PARSE(s, flags, d) rvn_def_parse((const uint8_t *)(s), sizeof(s) - 1, flags, d)

static void synthetic(struct rvn_def *d)
{
    static const char fixture[] =
        "#define F 0x10\r\n#define END 1\r\n#define BEGIN 0\r\n"
        "// c1\r\n/* c2\r\n*/\r\nMODULE \"Demo\"\r\n"
        "BEGIN\r\n  NAME \"Test\"\r\n  NUM -12 +3.5 0x2a\r\n"
        "  SUB BEGIN\r\n    PATH \"Town\\Shop.i2d\"\r\n  END\r\nEND\r\n"
        "PROP 1\r\n\r\nBEGIN\r\n  INNER 2\r\nEND\r\n";
    static const char open_quote[] = "NAME \"Open\r\nNEXT 1\r\n";
    static const char dotted[] =
        "MODULE BEGIN\nACTOR.BEGIN\nACTOR.END\n"
        "NUM 1.foo 1.5 .5 +.5 -.5 .foo\n\"KEY\" 1\nKEY 2\nEND\n";
    static const char mixed_eol[] = "FIRST 1\r// comment\rNEXT 2\r\nLAST 3\r\n";
    static const char cr_open_quote[] = "\"abc\rNEXT 2\r";
    char edited[sizeof fixture];

    CHECK(PARSE("", 0, d) == RVN_DEF_OK);
    CHECK(d->node_count == 1 && d->tok_count == 0);
    CHECK(PARSE("BLOCK .\nBEGIN\nEND\nBLOCK 1\nBEGIN\nEND\n"
                "BLOCK \"Real\"\nBEGIN\nEND\n", 0, d) == RVN_DEF_OK);
    CHECK(rvn_def_find_block(d, 0, "BLOCK", ".") == UINT32_MAX);
    CHECK(rvn_def_find_block(d, 0, "BLOCK", "1") == UINT32_MAX);
    CHECK(rvn_def_find_block(d, 0, "BLOCK", "Real") != UINT32_MAX);

    CHECK(PARSE(fixture, 0, d) == RVN_DEF_OK);
    uint32_t mod = rvn_def_find_block(d, 0, "MODULE", "Demo");
    CHECK(mod != UINT32_MAX && mod > 0 && d->nodes[mod].kind == RVN_DEF_NODE_BLOCK);
    uint32_t name = rvn_def_find_prop(d, mod, "NAME");
    CHECK(name != UINT32_MAX && name > 0 && d->nodes[name].kind == RVN_DEF_NODE_STMT);
    CHECK(d->nodes[name].tok_count == 2 && d->nodes[name].line == 9);
    size_t tok = d->nodes[name].first_tok;
    CHECK(d->tokens[tok].kind == RVN_DEF_TOK_IDENT);
    CHECK(d->tokens[tok + 1].kind == RVN_DEF_TOK_STRING);
    CHECK(strcmp(rvn_def_tok_text(d, tok), "NAME") == 0);
    CHECK(strcmp(rvn_def_tok_text(d, tok + 1), "Test") == 0);
    uint32_t sub = rvn_def_find_block(d, mod, "SUB", NULL);
    CHECK(sub != UINT32_MAX && d->max_depth == 2);
    uint32_t path = rvn_def_find_prop(d, sub, "PATH");
    CHECK(path != UINT32_MAX && d->nodes[path].tok_count == 2);
    size_t path_tok = d->nodes[path].first_tok + 1;
    CHECK(d->tokens[path_tok].kind == RVN_DEF_TOK_STRING);
    CHECK(strcmp(rvn_def_tok_text(d, path_tok), "Town\\Shop.i2d") == 0);

    uint32_t prop = rvn_def_find_prop(d, 0, "PROP");
    CHECK(prop != UINT32_MAX);
    uint32_t bare = d->nodes[prop].next_sibling;
    CHECK(bare != UINT32_MAX && d->nodes[bare].parent == 0);
    CHECK(d->nodes[bare].kind == RVN_DEF_NODE_BLOCK && d->nodes[bare].tok_count == 0);
    CHECK(rvn_def_find_prop(d, bare, "INNER") != UINT32_MAX);

    uint64_t hash = rvn_def_hash(d);
    CHECK(PARSE(fixture, 0, d) == RVN_DEF_OK && rvn_def_hash(d) == hash);
    memcpy(edited, fixture, sizeof edited);
    memcpy(strstr(edited, "Test"), "Best", 4);
    CHECK(PARSE(edited, 0, d) == RVN_DEF_OK && rvn_def_hash(d) != hash);

    CHECK(PARSE(open_quote, 0, d) == RVN_DEF_ERR_FORMAT);
    CHECK(PARSE(open_quote, RVN_DEF_F_EOL_QUOTES, d) == RVN_DEF_OK);
    CHECK(d->eol_quote_recoveries == 1);
    CHECK(PARSE("\"eof", 0, d) == RVN_DEF_ERR_FORMAT);
    CHECK(PARSE("\"eof", RVN_DEF_F_EOL_QUOTES, d) == RVN_DEF_ERR_FORMAT);
    CHECK(PARSE("\"eof\\", 0, d) == RVN_DEF_ERR_FORMAT);
    CHECK(PARSE("\"eof\\", RVN_DEF_F_EOL_QUOTES, d) == RVN_DEF_ERR_FORMAT);

    CHECK(PARSE("M BEGIN\nBEGIN.END 1\nEND.PROP 2\nACTOR.BEGIN\nACTOR.END\nEND\n",
                0, d) == RVN_DEF_OK);
    mod = rvn_def_find_block(d, 0, "M", NULL);
    CHECK(mod != UINT32_MAX && d->max_depth == 1);
    uint32_t begin = rvn_def_find_prop(d, mod, "BEGIN");
    CHECK(begin != UINT32_MAX && d->nodes[begin].tok_count == 4);
    tok = d->nodes[begin].first_tok;
    CHECK(d->tokens[tok + 1].kind == RVN_DEF_TOK_PUNCT);
    CHECK(strcmp(rvn_def_tok_text(d, tok + 1), ".") == 0);
    CHECK(d->tokens[tok + 2].kind == RVN_DEF_TOK_IDENT);
    CHECK(strcmp(rvn_def_tok_text(d, tok + 2), "END") == 0);
    CHECK(d->tokens[tok + 3].kind == RVN_DEF_TOK_NUMBER);
    CHECK(strcmp(rvn_def_tok_text(d, tok + 3), "1") == 0);

    uint32_t end = rvn_def_find_prop(d, mod, "END");
    CHECK(end != UINT32_MAX && d->nodes[end].tok_count == 4);
    tok = d->nodes[end].first_tok;
    CHECK(d->tokens[tok + 1].kind == RVN_DEF_TOK_PUNCT);
    CHECK(strcmp(rvn_def_tok_text(d, tok + 1), ".") == 0);
    CHECK(d->tokens[tok + 2].kind == RVN_DEF_TOK_IDENT);
    CHECK(strcmp(rvn_def_tok_text(d, tok + 2), "PROP") == 0);
    CHECK(d->tokens[tok + 3].kind == RVN_DEF_TOK_NUMBER);
    CHECK(strcmp(rvn_def_tok_text(d, tok + 3), "2") == 0);

    CHECK(PARSE("M BEGIN\nBEGIN /* c */ . END 1\nEND /* c */ .PROP 2\n"
                "ACTOR /* c */ . END\nEND\n", 0, d) == RVN_DEF_OK);
    mod = rvn_def_find_block(d, 0, "M", NULL);
    CHECK(mod != UINT32_MAX && d->max_depth == 1);
    begin = rvn_def_find_prop(d, mod, "BEGIN");
    CHECK(begin != UINT32_MAX && d->nodes[begin].tok_count == 4);
    end = rvn_def_find_prop(d, mod, "END");
    CHECK(end != UINT32_MAX && d->nodes[end].tok_count == 4);

    CHECK(PARSE(dotted, 0, d) == RVN_DEF_OK);
    mod = rvn_def_find_block(d, 0, "MODULE", NULL);
    CHECK(mod != UINT32_MAX && d->max_depth == 1 && d->node_count == 7);
    uint32_t num = rvn_def_find_prop(d, mod, "NUM");
    CHECK(num != UINT32_MAX && d->nodes[num].tok_count == 10);
    CHECK(d->nodes[num].line == 4);
    tok = d->nodes[num].first_tok + 1;
    CHECK(d->tokens[tok].kind == RVN_DEF_TOK_NUMBER);
    CHECK(strcmp(rvn_def_tok_text(d, tok), "1") == 0);
    CHECK(d->tokens[tok + 1].kind == RVN_DEF_TOK_PUNCT);
    CHECK(strcmp(rvn_def_tok_text(d, tok + 1), ".") == 0);
    CHECK(d->tokens[tok + 2].kind == RVN_DEF_TOK_IDENT);
    CHECK(strcmp(rvn_def_tok_text(d, tok + 2), "foo") == 0);
    CHECK(d->tokens[tok + 3].kind == RVN_DEF_TOK_NUMBER);
    CHECK(strcmp(rvn_def_tok_text(d, tok + 3), "1.5") == 0);
    const char *leading_dot[] = {".5", "+.5", "-.5"};
    for (size_t i = 0; i < sizeof leading_dot / sizeof leading_dot[0]; ++i) {
        CHECK(d->tokens[tok + 4 + i].kind == RVN_DEF_TOK_NUMBER);
        CHECK(strcmp(rvn_def_tok_text(d, tok + 4 + i), leading_dot[i]) == 0);
    }
    CHECK(d->tokens[tok + 7].kind == RVN_DEF_TOK_PUNCT);
    CHECK(strcmp(rvn_def_tok_text(d, tok + 7), ".") == 0);
    CHECK(d->tokens[tok + 8].kind == RVN_DEF_TOK_IDENT);
    CHECK(strcmp(rvn_def_tok_text(d, tok + 8), "foo") == 0);

    uint32_t key = rvn_def_find_prop(d, mod, "KEY");
    CHECK(key != UINT32_MAX && d->nodes[key].kind == RVN_DEF_NODE_STMT);
    CHECK(d->nodes[key].tok_count == 2 && d->nodes[key].line == 6);
    tok = d->nodes[key].first_tok;
    CHECK(d->tokens[tok].kind == RVN_DEF_TOK_IDENT);
    CHECK(strcmp(rvn_def_tok_text(d, tok), "KEY") == 0);
    CHECK(strcmp(rvn_def_tok_text(d, tok + 1), "2") == 0);

    CHECK(PARSE("M BEGIN\n. END\n", 0, d) == RVN_DEF_OK);
    mod = rvn_def_find_block(d, 0, "M", NULL);
    CHECK(mod != UINT32_MAX && d->max_depth == 1 && d->node_count == 3);
    uint32_t dot = d->nodes[mod].first_child;
    CHECK(dot != UINT32_MAX && d->nodes[dot].kind == RVN_DEF_NODE_STMT);
    CHECK(d->nodes[dot].parent == mod && d->nodes[dot].tok_count == 1);
    tok = d->nodes[dot].first_tok;
    CHECK(d->tokens[tok].kind == RVN_DEF_TOK_PUNCT);
    CHECK(strcmp(rvn_def_tok_text(d, tok), ".") == 0);

    CHECK(PARSE(mixed_eol, 0, d) == RVN_DEF_OK);
    uint32_t first = rvn_def_find_prop(d, 0, "FIRST");
    uint32_t next = rvn_def_find_prop(d, 0, "NEXT");
    uint32_t last = rvn_def_find_prop(d, 0, "LAST");
    CHECK(first != UINT32_MAX && next != UINT32_MAX && last != UINT32_MAX);
    CHECK(d->nodes[first].tok_count == 2 && d->nodes[first].line == 1);
    CHECK(d->nodes[next].tok_count == 2 && d->nodes[next].line == 3);
    CHECK(d->nodes[last].tok_count == 2 && d->nodes[last].line == 4);

    CHECK(PARSE(cr_open_quote, 0, d) == RVN_DEF_ERR_FORMAT);
    CHECK(PARSE(cr_open_quote, RVN_DEF_F_EOL_QUOTES, d) == RVN_DEF_OK);
    CHECK(d->eol_quote_recoveries == 1);
    next = rvn_def_find_prop(d, 0, "NEXT");
    CHECK(next != UINT32_MAX && d->nodes[next].tok_count == 2 && d->nodes[next].line == 2);
    tok = d->nodes[next].first_tok + 1;
    CHECK(d->tokens[tok].kind == RVN_DEF_TOK_NUMBER);
    CHECK(strcmp(rvn_def_tok_text(d, tok), "2") == 0);

    static const char continued[] = "ATTACK \"jab\", 1, \\\r\n  2, \\\n  3 // tail\r\n";
    CHECK(PARSE(continued, 0, d) == RVN_DEF_OK);
    CHECK(d->node_count == 4 && d->tok_count == 10 && d->line_count == 4);
    CHECK(d->nodes[1].tok_count == 6 && d->nodes[2].tok_count == 3 &&
          d->nodes[3].tok_count == 1);
    CHECK(d->tokens[5].kind == RVN_DEF_TOK_PUNCT &&
          strcmp(rvn_def_tok_text(d, 5), "\\") == 0);
    CHECK(d->tokens[8].kind == RVN_DEF_TOK_PUNCT &&
          strcmp(rvn_def_tok_text(d, 8), "\\") == 0);

    CHECK(PARSE(continued, RVN_DEF_F_LINE_CONT, d) == RVN_DEF_OK);
    CHECK(d->node_count == 2 && d->tok_count == 8 && d->line_count == 4);
    CHECK(rvn_def_find_prop(d, 0, "ATTACK") == 1);
    CHECK(d->nodes[1].kind == RVN_DEF_NODE_STMT &&
          d->nodes[1].tok_count == 8 && d->nodes[1].line == 1);
    CHECK(d->tokens[5].line == 2 && d->tokens[5].col == 3 &&
          strcmp(rvn_def_tok_text(d, 5), "2") == 0);
    CHECK(d->tokens[6].line == 2 && d->tokens[6].col == 4);
    CHECK(d->tokens[7].line == 3 && d->tokens[7].col == 3 &&
          strcmp(rvn_def_tok_text(d, 7), "3") == 0);

    CHECK(PARSE("A \\ \t// comment\r B", RVN_DEF_F_LINE_CONT, d) == RVN_DEF_OK);
    CHECK(d->node_count == 2 && d->tok_count == 2 && d->line_count == 2);
    CHECK(d->tokens[1].line == 2 && d->tokens[1].col == 2);
    CHECK(PARSE("A \\ B\n", RVN_DEF_F_LINE_CONT, d) == RVN_DEF_OK);
    CHECK(d->tokens[1].kind == RVN_DEF_TOK_PUNCT &&
          strcmp(rvn_def_tok_text(d, 1), "\\") == 0);
    CHECK(PARSE("A \\ // comment", RVN_DEF_F_LINE_CONT, d) == RVN_DEF_OK);
    CHECK(d->tok_count == 2 && d->tokens[1].kind == RVN_DEF_TOK_PUNCT);
    CHECK(PARSE("A \\ // nul\0\n", RVN_DEF_F_LINE_CONT, d) == RVN_DEF_ERR_FORMAT);
}

static void adversarial(struct rvn_def *d)
{
    static const struct { const char *buf; size_t len; } malformed[] = {
        {"\0", 1}, {"//\0\n", 4}, {"\"a\0\"", 4}, {"\x07", 1},
        {"/* x", 4}, {"END", 3}, {"BEGIN\nA 1\n", 10},
        {". END\n", sizeof ". END\n" - 1},
        {"0x", 2}, {"A @ B", 5}, {"\x80", 1},
        {"#bogus BEGIN\n", sizeof "#bogus BEGIN\n" - 1},
        {"#define-extra BEGIN\n", sizeof "#define-extra BEGIN\n" - 1},
        {"#define.x BEGIN\n", sizeof "#define.x BEGIN\n" - 1},
        {"BEGIN #define F 1\nEND\n", sizeof "BEGIN #define F 1\nEND\n" - 1},
        {"END #define F 1\n", sizeof "END #define F 1\n" - 1},
        {"#define\n", sizeof "#define\n" - 1},
        {"#define F\n", sizeof "#define F\n" - 1},
        {"#define 1 2\n", sizeof "#define 1 2\n" - 1},
        {"#define/x 1\n", sizeof "#define/x 1\n" - 1},
    };
    unsigned char *snapshot = malloc(sizeof *d);
    const size_t oversized_len = (size_t)RVN_DEF_MAX_BYTES + 1;
    uint8_t *oversized = calloc(oversized_len, 1);
    char nested[33 * (sizeof "BEGIN\n" - 1)];

    CHECK(snapshot && oversized);
    for (size_t i = 0; i < sizeof nested; i += sizeof "BEGIN\n" - 1)
        memcpy(nested + i, "BEGIN\n", sizeof "BEGIN\n" - 1);
    memcpy(snapshot, d, sizeof *d);
    uint64_t hash = rvn_def_hash(d);

#define UNTOUCHED() CHECK(memcmp(snapshot, d, sizeof *d) == 0 && rvn_def_hash(d) == hash)
    CHECK(rvn_def_parse(NULL, 0, 0, d) == RVN_DEF_ERR_ARG);
    UNTOUCHED();
    CHECK(PARSE("", 0, NULL) == RVN_DEF_ERR_ARG);
    UNTOUCHED();
    CHECK(PARSE("", 4, d) == RVN_DEF_ERR_ARG);
    UNTOUCHED();
    for (size_t i = 0; i < sizeof malformed / sizeof malformed[0]; ++i) {
        CHECK(rvn_def_parse((const uint8_t *)malformed[i].buf, malformed[i].len,
                            0, d) == RVN_DEF_ERR_FORMAT);
        UNTOUCHED();
    }
    CHECK(rvn_def_parse(oversized, oversized_len, 0, d) == RVN_DEF_ERR_LIMIT);
    UNTOUCHED();
    CHECK(rvn_def_parse((const uint8_t *)nested, sizeof nested, 0, d) == RVN_DEF_ERR_LIMIT);
    UNTOUCHED();
#undef UNTOUCHED
    free(oversized);
    free(snapshot);
}

static void owner_corpus(const char *root)
{
    static const char *const sources[] = {
        "imagery.rvi", "resources.rvr", "Modules/Ahkuilon.rvm",
        "Modules/Deathmatch1.rvm", "Modules/Deathmatch2.rvm", "Modules/Deathmatch3.rvm",
        "Modules/Deathmatch4.rvm", "Modules/Deathmatch5.rvm", "Modules/Deathmatch6.rvm",
        "Modules/Demo",
    };
    struct rvn_def *d = malloc(sizeof *d);
    struct rvn_vfs *vfs = malloc(sizeof *vfs);
    size_t defs = 0, scripts = 0, chars = 0;

    CHECK(d && vfs);
    rvn_def_init(d);
    for (size_t i = 0; i < sizeof sources / sizeof sources[0]; ++i) {
        size_t cap = strlen(root) + strlen(sources[i]) + 2;
        char *path = malloc(cap);
        struct rvn_vfs_entry_info *entries = NULL;
        size_t cnt = 0;
        CHECK(path);
        snprintf(path, cap, "%s/%s", root, sources[i]);
        rvn_vfs_init(vfs);
        if (i + 1 == sizeof sources / sizeof sources[0])
            CHECK(rvn_vfs_mount_dir(vfs, path) == 0);
        else
            CHECK(rvn_vfs_mount_zip(vfs, path) == 0);
        free(path);
        CHECK(rvn_vfs_list(vfs, "", &entries, &cnt) == 0);
        for (size_t j = 0; j < cnt; ++j) {
            const char *file = entries[j].path;
            const char *base = strrchr(file, '/');
            base = base ? base + 1 : file;
            const char *ext = strrchr(base, '.');
            if (ext && strcasecmp(ext, ".def") == 0)
                ++defs;
            else if (ext && strcasecmp(ext, ".s") == 0)
                ++scripts;
            else
                continue;

            uint8_t *buf = NULL;
            size_t len = 0;
            unsigned flags = 0, recoveries = 0;
            CHECK(rvn_vfs_read(vfs, file, RVN_VFS_HARD_MAX_READ, &buf, &len) == 0);
            if (strcasecmp(base, "char.def") == 0) {
                ++chars;
                CHECK(rvn_def_parse(buf, len, 0, d) == RVN_DEF_ERR_FORMAT);
                flags = RVN_DEF_F_EOL_QUOTES;
                recoveries = 7;
            }
            CHECK(rvn_def_parse(buf, len, flags, d) == RVN_DEF_OK);
            CHECK(d->eol_quote_recoveries == recoveries && d->max_depth <= 8);
            uint64_t hash = rvn_def_hash(d);
            CHECK(rvn_def_parse(buf, len, flags, d) == RVN_DEF_OK && rvn_def_hash(d) == hash);
            if (flags == RVN_DEF_F_EOL_QUOTES) {
                flags |= RVN_DEF_F_LINE_CONT;
                CHECK(rvn_def_parse(buf, len, flags, d) == RVN_DEF_OK);
                CHECK(d->eol_quote_recoveries == 7);
                CHECK(rvn_def_find_block(d, 0, "CHARACTER", NULL) != UINT32_MAX);
                hash = rvn_def_hash(d);
                CHECK(rvn_def_parse(buf, len, flags, d) == RVN_DEF_OK &&
                      rvn_def_hash(d) == hash);
            }
            free(buf);
        }
        free(entries);
        rvn_vfs_destroy(vfs);
    }
    fprintf(stderr, "owner corpus: %zu DEF, %zu S (%zu char.def strict->EOL recovery)\n", defs, scripts, chars);
    CHECK(defs == 62 && scripts == 19 && chars == 1);
    rvn_def_free(d);
    free(d);
    free(vfs);
}

int main(int argc, char **argv)
{
    struct rvn_def *d = malloc(sizeof *d);
    CHECK(d);
    rvn_def_init(d);
    synthetic(d);
    adversarial(d);
    rvn_def_free(d);
    free(d);
    const char *owner = getenv("RVN_OWNER_DIR");
    if ((!owner || !*owner) && argc > 1)
        owner = argv[1];
    if (owner && *owner)
        owner_corpus(owner);
    return EXIT_SUCCESS;
}
