/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "fmt/save.h"
#include "vfs/vfs.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static const uint8_t chr_bytes[] = {
    'P', 'L', 'Y', 'R', 15, 0, 0, 0,
    1, 0, 2, 0, 3, 0, 4, 0,
    26, 0, 24, 0, 1, 2, 3, 4,
    'H' ^ 0x80, 'e' ^ 0x80, 'r' ^ 0x80, 'o' ^ 0x80,
    0x34, 0x12, 0, 0, 0xff, 0xff, 0xff, 0xff, 2, 0, 0, 0, 3, 0, 0, 0,
    0x80, 0xab,
};

enum { SAV_RECORD_END = 0x84 + 1 + 4 + 4 };

static const uint8_t sav_bytes[] = {
    [0] = 42, [4] = 0xab, [0x18] = 2, [0x1c] = 15,
    [0x20] = 't', 'e', 's', 't',
    [0x80] = 1,
    [0x84] = 4, 'F' ^ 0x80, 'l' ^ 0x80, 'a' ^ 0x80, 'g' ^ 0x80,
    0xfe, 0xff, 0xff, 0xff,
    [SAV_RECORD_END] = 0x80, 0xcd,
};

static void chr_round_trip(const uint8_t *buf, size_t len, struct rvn_chr *chr)
{
    uint8_t *written = NULL;
    size_t size = 0;
    CHECK(rvn_chr_parse(buf, len, chr) == RVN_SAVE_OK);
    CHECK(rvn_chr_write(chr, &written, &size) == RVN_SAVE_OK);
    CHECK(size == len && memcmp(buf, written, len) == 0);
    free(written);
}

static void sav_round_trip(const uint8_t *buf, size_t len, struct rvn_sav *sav)
{
    uint8_t *written = NULL;
    size_t size = 0;
    CHECK(rvn_sav_parse(buf, len, sav) == RVN_SAVE_OK);
    CHECK(rvn_sav_write(sav, &written, &size) == RVN_SAVE_OK);
    CHECK(size == len && memcmp(buf, written, len) == 0);
    free(written);
}

static void synthetic(void)
{
    struct rvn_chr chr = {0};
    struct rvn_sav sav = {0};

    chr_round_trip(chr_bytes, sizeof chr_bytes, &chr);
    CHECK(strcmp(chr.name, "Hero") == 0 && chr.x == -1);
    uint64_t chr_hash = rvn_chr_hash(&chr);
    chr_round_trip(chr_bytes, sizeof chr_bytes, &chr);
    CHECK(rvn_chr_hash(&chr) == chr_hash);
    chr.name[chr.name_len + 1] = 'p';
    CHECK(rvn_chr_hash(&chr) == chr_hash);
    ++chr.x;
    CHECK(rvn_chr_hash(&chr) != chr_hash);

    sav_round_trip(sav_bytes, sizeof sav_bytes, &sav);
    CHECK(sav.var_count == 1 && sav.vars[0].value == -2);
    CHECK(rvn_sav_find_var(&sav, "fLaG") == &sav.vars[0]);
    CHECK(rvn_sav_find_var(&sav, "missing") == NULL);
    CHECK(rvn_sav_find_var(&sav, NULL) == NULL);
    CHECK(rvn_sav_find_var(NULL, "Flag") == NULL);
    uint64_t sav_hash = rvn_sav_hash(&sav);
    sav_round_trip(sav_bytes, sizeof sav_bytes, &sav);
    CHECK(rvn_sav_hash(&sav) == sav_hash);
    sav.module_name[5] = 'p';
    CHECK(rvn_sav_hash(&sav) == 0);
    sav.module_name[5] = '\0';
    sav.vars[0].name[sav.vars[0].name_len + 1] = 'p';
    CHECK(rvn_sav_hash(&sav) == sav_hash);
    sav.module_name[0] = (char)0x80;
    CHECK(rvn_sav_hash(&sav) == 0);
    sav.module_name[0] = 't';
    ++sav.vars[0].value;
    CHECK(rvn_sav_hash(&sav) != sav_hash);

    rvn_chr_free(&chr);
    rvn_sav_free(&sav);
}

static void synthetic_builders(void)
{
    struct rvn_chr c = {0}, clone = {0}, parsed = {0};
    struct rvn_sav s = {0}, copy = {0}, readback = {0};
    uint8_t *bytes = NULL;
    size_t len = 0;
    uint16_t face, level;
    int32_t value;
    struct rvn_sav_player_info info;
    CHECK(rvn_chr_build_default(&c, "A", 0x81) == RVN_SAVE_OK);
    CHECK(rvn_chr_clone(&c, &clone) == RVN_SAVE_OK && clone.tail != c.tail);
    uint16_t body = c.body_size, primary = c.primary_size;
    const char *names[] = {"Longer Hero", "Z"};
    for (size_t i = 0; i < 2; ++i) {
        CHECK(rvn_chr_set_name(&clone, names[i]));
        CHECK(clone.body_size == body - 1u + strlen(names[i]));
        CHECK(clone.primary_size == primary - 1u + strlen(names[i]));
        CHECK(rvn_chr_write(&clone, &bytes, &len) == RVN_SAVE_OK);
        CHECK(rvn_chr_parse(bytes, len, &parsed) == RVN_SAVE_OK);
        CHECK(strcmp(parsed.name, names[i]) == 0 && parsed.body_size == clone.body_size &&
              parsed.primary_size == clone.primary_size);
        free(bytes);
    }
    CHECK(rvn_chr_set_pose(&clone, 5, 123, 456, 7, 42));
    CHECK(rvn_chr_get_level_face(&clone, &face, &level) && face == 42 && level == 5);
    CHECK(clone.x == 123 && clone.y == 456 && clone.z == 7 && c.x != clone.x);
    s.version = RVN_SAVE_VERSION;
    CHECK(rvn_sav_build_default_player_tail(&s, "Hero", 2, 10, 20, 3, 4) == RVN_SAVE_OK);
    CHECK(rvn_sav_inspect_player(&s, &info) && info.tail_off == 8 &&
          info.x == 10 && info.y == 20 && info.z == 3 && info.level_id == 2 && info.face == 4);
    CHECK(rvn_sav_player_find_stat(&s, "HLT", &value));
    CHECK(rvn_sav_clone(&s, &copy) == RVN_SAVE_OK && copy.tail != s.tail);
    CHECK(rvn_sav_player_set_stat(&copy, "HLT", 123));
    CHECK(rvn_sav_player_set_pose(&copy, 5, 30, 40, 6, 7));
    CHECK(rvn_sav_player_find_stat(&s, "HLT", &value) && value != 123);
    CHECK(rvn_sav_write(&copy, &bytes, &len) == RVN_SAVE_OK);
    CHECK(rvn_sav_parse(bytes, len, &readback) == RVN_SAVE_OK);
    CHECK(rvn_sav_inspect_player(&readback, &info) && info.level_id == 5 &&
          info.x == 30 && info.y == 40 && info.z == 6 && info.face == 7);
    CHECK(rvn_sav_player_find_stat(&readback, "HLT", &value) && value == 123);
    free(bytes);
    rvn_chr_free(&c); rvn_chr_free(&clone); rvn_chr_free(&parsed);
    rvn_sav_free(&s); rvn_sav_free(&copy); rvn_sav_free(&readback);
}

static void check_sav_renames(const struct rvn_sav *original)
{
    struct rvn_sav baseline = {0}, renamed = {0}, parsed = {0};
    struct rvn_sav_player_info before, after;
    CHECK(rvn_sav_clone(original, &baseline) == RVN_SAVE_OK);
    CHECK(rvn_sav_inspect_player(&baseline, &before));
    if (before.name_len < 2 || before.name_len == RVN_CHR_MAX_NAME) {
        CHECK(rvn_sav_player_set_name(&baseline, "Hero"));
        CHECK(rvn_sav_inspect_player(&baseline, &before));
    }

    size_t lengths[] = {before.name_len - 1u, before.name_len, before.name_len + 1u};
    size_t old_fields = before.tail_off + 16u + before.name_len;
    size_t suffix_len = baseline.tail_len - old_fields;
    for (size_t i = 0; i < sizeof lengths / sizeof lengths[0]; ++i) {
        char name[RVN_CHR_MAX_NAME + 1];
        memset(name, before.name[0] == 'R' ? 'S' : 'R', lengths[i]);
        name[lengths[i]] = '\0';
        CHECK(rvn_sav_clone(&baseline, &renamed) == RVN_SAVE_OK);
        CHECK(rvn_sav_player_set_name(&renamed, name));
        uint8_t *bytes = NULL;
        size_t len = 0;
        CHECK(rvn_sav_write(&renamed, &bytes, &len) == RVN_SAVE_OK);
        CHECK(rvn_sav_parse(bytes, len, &parsed) == RVN_SAVE_OK);
        free(bytes);
        CHECK(rvn_sav_inspect_player(&parsed, &after));
        CHECK(strcmp(after.name, name) == 0 && after.tail_off == before.tail_off);
        CHECK(after.body_size == before.body_size - before.name_len + lengths[i]);
        CHECK(after.primary_size == (before.primary_size ?
              before.primary_size - before.name_len + lengths[i] : 0));
        CHECK(after.x == before.x && after.y == before.y && after.z == before.z &&
              after.face == before.face && after.level_id == before.level_id);
        CHECK(after.stat_count == before.stat_count);
        size_t new_fields = after.tail_off + 16u + after.name_len;
        CHECK(parsed.tail_len == new_fields + suffix_len);
        CHECK(memcmp(parsed.tail, baseline.tail, before.tail_off + 8u) == 0);
        CHECK(memcmp(parsed.tail + new_fields, baseline.tail + old_fields, suffix_len) == 0);
        CHECK(parsed.var_count == baseline.var_count);
        for (size_t v = 0; v < baseline.var_count; ++v) {
            CHECK(strcmp(parsed.vars[v].name, baseline.vars[v].name) == 0);
            CHECK(parsed.vars[v].value == baseline.vars[v].value);
        }
    }
    CHECK(!rvn_sav_player_set_name(&renamed, ""));
    rvn_sav_free(&baseline);
    rvn_sav_free(&renamed);
    rvn_sav_free(&parsed);
}

static void synthetic_sav_rename(void)
{
    static const uint8_t trailing[] = {0x13, 0x37, 0x00, 0xf0};
    struct rvn_sav s = {0};
    CHECK(rvn_sav_parse(sav_bytes, sizeof sav_bytes, &s) == RVN_SAVE_OK);
    CHECK(rvn_sav_build_default_player_tail(&s, "Hero", 2, 10, 20, 3, 4) == RVN_SAVE_OK);
    CHECK(rvn_sav_player_set_stat(&s, "HLT", 123));
    uint8_t *tail = realloc(s.tail, s.tail_len + sizeof trailing);
    CHECK(tail != NULL);
    s.tail = tail;
    memcpy(s.tail + s.tail_len, trailing, sizeof trailing);
    s.tail_len += sizeof trailing;
    check_sav_renames(&s);
    rvn_sav_free(&s);
}

static void owner_player(const struct rvn_sav *original, int demo)
{
    struct rvn_sav copy = {0}, parsed = {0};
    struct rvn_sav_player_info before, after;
    int32_t value;
    uint8_t *bytes = NULL;
    size_t len = 0;
    CHECK(rvn_sav_inspect_player(original, &before));
    CHECK(before.tail_off == (demo ? 84u : 8u));
    CHECK(before.x == (demo ? 1952 : 1212) && before.y == (demo ? 21080 : 545) &&
          before.z == (demo ? 36 : 17) && before.level_id == (demo ? 10 : 2) &&
          before.stat_count == (demo ? 88 : 90));
    CHECK(rvn_sav_player_find_stat(original, "HLT", &value) && value == (demo ? 230 : 25));
    CHECK(rvn_sav_player_find_stat(original, demo ? "LEV" : "STRN", &value) &&
          value == (demo ? 6 : 16));
    if (demo) CHECK(rvn_sav_player_find_stat(original, "ATKL", &value) && value == 18);
    CHECK(rvn_sav_clone(original, &copy) == RVN_SAVE_OK);
    CHECK(rvn_sav_player_set_stat(&copy, "HLT", demo ? 240 : 180));
    if (!demo) {
        CHECK(rvn_sav_player_set_pose(&copy, 5, 1300, 600, 20, before.face));
        CHECK(rvn_sav_player_set_stat(&copy, "LEV", 4));
        CHECK(rvn_sav_player_set_stat(&copy, "EXP", 4500));
        CHECK(rvn_sav_player_set_stat(&copy, "ATKL", 3));
    }
    CHECK(rvn_sav_write(&copy, &bytes, &len) == RVN_SAVE_OK);
    CHECK(rvn_sav_parse(bytes, len, &parsed) == RVN_SAVE_OK);
    CHECK(rvn_sav_inspect_player(&parsed, &after));
    CHECK(rvn_sav_player_find_stat(&parsed, "HLT", &value) && value == (demo ? 240 : 180));
    if (!demo) {
        CHECK(after.x == 1300 && after.y == 600 && after.z == 20 && after.level_id == 5);
        CHECK(rvn_sav_player_find_stat(&parsed, "LEV", &value) && value == 4);
        CHECK(rvn_sav_player_find_stat(&parsed, "EXP", &value) && value == 4500);
        CHECK(rvn_sav_player_find_stat(&parsed, "ATKL", &value) && value == 3);
    } else CHECK(memcmp(original->tail, parsed.tail, 80) == 0);
    CHECK(before.items_off <= original->tail_len && after.items_off <= parsed.tail_len);
    CHECK(original->tail_len - before.items_off == parsed.tail_len - after.items_off);
    CHECK(memcmp(original->tail + before.items_off, parsed.tail + after.items_off,
                 original->tail_len - before.items_off) == 0);
    free(bytes); rvn_sav_free(&copy); rvn_sav_free(&parsed);
}

static void synthetic_chr_stats(void)
{
    enum { TAIL_AT = 44, STATS_AT = TAIL_AT + 37, ANIM_AT = STATS_AT + 3 * 8 };
    static const uint8_t chr_tail[] = {
        [36] = 3,
        250, 0, 0, 0, 'H' ^ 0x80, 'L' ^ 0x80, 'T' ^ 0x80, 0x80,
        0, 0, 0, 0x80, 'A' ^ 0x80, '1' ^ 0x80, 'B' ^ 0x80, '2' ^ 0x80,
        10, 0, 0, 0, 'H' ^ 0x80, 'L' ^ 0x80, 'T' ^ 0x80, 0x80,
        1, 4, 'w', 'a', 'l', 'k', 0xab,
    };
    uint8_t bytes[TAIL_AT + sizeof chr_tail];
    memcpy(bytes, chr_bytes, TAIL_AT);
    bytes[16] = sizeof bytes - 20;
    memcpy(bytes + TAIL_AT, chr_tail, sizeof chr_tail);

    struct rvn_chr chr = {0};
    struct rvn_chr_stat stat;
    int32_t value = 0;
    char anim[5];
    chr_round_trip(bytes, sizeof bytes, &chr);
    CHECK(rvn_chr_stat_count(&chr) == 3);
    CHECK(rvn_chr_stat_at(&chr, 0, &stat) && strcmp(stat.tag, "HLT") == 0 &&
          stat.value == 250);
    CHECK(rvn_chr_stat_at(&chr, 1, &stat) && strcmp(stat.tag, "A1B2") == 0 &&
          stat.value == INT32_MIN);
    CHECK(!rvn_chr_stat_at(&chr, 3, &stat) && stat.value == INT32_MIN);
    CHECK(!rvn_chr_stat_at(&chr, UINT32_MAX, &stat));
    CHECK(!rvn_chr_stat_at(&chr, 0, NULL));
    CHECK(rvn_chr_find_stat(&chr, "hLt", &value) && value == 250);
    CHECK(rvn_chr_find_stat(&chr, "a1b2", &value) && value == INT32_MIN);
    CHECK(!rvn_chr_find_stat(&chr, "HL", &value) && value == INT32_MIN);
    CHECK(!rvn_chr_find_stat(&chr, "A1B2X", &value));
    CHECK(!rvn_chr_find_stat(&chr, NULL, &value));
    CHECK(!rvn_chr_find_stat(&chr, "HLT", NULL));
    CHECK(!rvn_chr_set_stat(&chr, "MAN", 42));
    CHECK(rvn_chr_anim_state(&chr, anim, sizeof anim) && strcmp(anim, "walk") == 0);
    CHECK(!rvn_chr_anim_state(&chr, anim, 4) && strcmp(anim, "walk") == 0);
    CHECK(!rvn_chr_anim_state(&chr, NULL, sizeof anim));

    CHECK(rvn_chr_set_stat(&chr, "hlt", -2));
    const uint8_t updated[] = {0xfe, 0xff, 0xff, 0xff};
    memcpy(bytes + STATS_AT, updated, sizeof updated);
    uint8_t *written = NULL;
    size_t written_len = 0;
    CHECK(rvn_chr_write(&chr, &written, &written_len) == RVN_SAVE_OK);
    CHECK(written_len == sizeof bytes && memcmp(written, bytes, sizeof bytes) == 0);
    CHECK(rvn_chr_parse(written, written_len, &chr) == RVN_SAVE_OK);
    free(written);
    CHECK(rvn_chr_find_stat(&chr, "HLT", &value) && value == -2);
    CHECK(rvn_chr_stat_at(&chr, 2, &stat) && stat.value == 10);

    for (size_t len = 0; len < ANIM_AT + 6 - TAIL_AT; ++len) {
        chr.tail_len = len;
        if (len < ANIM_AT - TAIL_AT) {
            CHECK(rvn_chr_stat_count(&chr) == 0);
            CHECK(!rvn_chr_stat_at(&chr, 0, &stat));
            CHECK(!rvn_chr_find_stat(&chr, "HLT", &value));
            CHECK(!rvn_chr_set_stat(&chr, "HLT", 1));
        } else {
            CHECK(rvn_chr_stat_count(&chr) == 3);
        }
        CHECK(!rvn_chr_anim_state(&chr, anim, sizeof anim));
    }
    chr.tail_len = sizeof chr_tail;
    const size_t last_tag = ANIM_AT - TAIL_AT - 4;
    chr.tail[last_tag] = 'h' ^ 0x80;
    CHECK(rvn_chr_stat_count(&chr) == 0);
    CHECK(!rvn_chr_set_stat(&chr, "HLT", 1));
    chr.tail[last_tag] = 0x80;
    CHECK(rvn_chr_stat_count(&chr) == 0);
    chr.tail[last_tag] = chr_tail[last_tag];
    chr.tail[last_tag + 1] = 0x80;
    CHECK(rvn_chr_stat_count(&chr) == 0);
    chr.tail[last_tag + 1] = chr_tail[last_tag + 1];

    const size_t anim_at = ANIM_AT - TAIL_AT;
    chr.tail[anim_at] = 2;
    CHECK(!rvn_chr_anim_state(&chr, anim, sizeof anim));
    chr.tail[anim_at] = 1;
    chr.tail[anim_at + 2] = 0x7f;
    CHECK(!rvn_chr_anim_state(&chr, anim, sizeof anim));
    CHECK(strcmp(anim, "walk") == 0);
    rvn_chr_free(&chr);
    CHECK(rvn_chr_stat_count(&chr) == 0);
    CHECK(!rvn_chr_anim_state(NULL, anim, sizeof anim));
}

static void chr_parse_error(const uint8_t *buf, size_t len, struct rvn_chr *chr,
                            enum rvn_save_err expected)
{
    unsigned char before[sizeof *chr];
    memcpy(before, chr, sizeof before);
    CHECK(rvn_chr_parse(buf, len, chr) == expected);
    CHECK(memcmp(before, chr, sizeof before) == 0);
}

static void sav_parse_error(const uint8_t *buf, size_t len, struct rvn_sav *sav,
                            enum rvn_save_err expected)
{
    unsigned char before[sizeof *sav];
    memcpy(before, sav, sizeof before);
    CHECK(rvn_sav_parse(buf, len, sav) == expected);
    CHECK(memcmp(before, sav, sizeof before) == 0);
}

static void chr_write_error(const struct rvn_chr *chr, enum rvn_save_err expected)
{
    uint8_t sentinel;
    uint8_t *out = &sentinel;
    size_t len = 123;
    CHECK(rvn_chr_write(chr, &out, &len) == expected);
    CHECK(out == &sentinel && len == 123);
}

static void sav_write_error(const struct rvn_sav *sav, enum rvn_save_err expected)
{
    uint8_t sentinel;
    uint8_t *out = &sentinel;
    size_t len = 123;
    CHECK(rvn_sav_write(sav, &out, &len) == expected);
    CHECK(out == &sentinel && len == 123);
}

static void adversarial(void)
{
    struct rvn_chr chr = {0};
    struct rvn_sav sav = {0};
    uint8_t bad_chr[sizeof chr_bytes];
    uint8_t bad_sav[sizeof sav_bytes];
    uint8_t sentinel;
    uint8_t *out = &sentinel;
    size_t len = 123;

    CHECK(rvn_chr_parse(chr_bytes, sizeof chr_bytes, NULL) == RVN_SAVE_ERR_ARG);
    CHECK(rvn_sav_parse(sav_bytes, sizeof sav_bytes, NULL) == RVN_SAVE_ERR_ARG);
    chr_round_trip(chr_bytes, sizeof chr_bytes, &chr);
    /* A SAV tail is optional, so use the record-only length for truncations. */
    sav_round_trip(sav_bytes, SAV_RECORD_END, &sav);
    chr_parse_error(NULL, sizeof chr_bytes, &chr, RVN_SAVE_ERR_ARG);
    sav_parse_error(NULL, SAV_RECORD_END, &sav, RVN_SAVE_ERR_ARG);
    chr_parse_error(chr_bytes, RVN_SAVE_MAX_BYTES + 1u, &chr, RVN_SAVE_ERR_LIMIT);
    sav_parse_error(sav_bytes, RVN_SAVE_MAX_BYTES + 1u, &sav, RVN_SAVE_ERR_LIMIT);
    for (size_t i = 0; i < sizeof chr_bytes; ++i)
        chr_parse_error(chr_bytes, i, &chr, RVN_SAVE_ERR_FORMAT);
    for (size_t i = 0; i < SAV_RECORD_END; ++i)
        sav_parse_error(sav_bytes, i, &sav, RVN_SAVE_ERR_FORMAT);

    memcpy(bad_chr, chr_bytes, sizeof bad_chr);
    memcpy(bad_sav, sav_bytes, sizeof bad_sav);
    bad_chr[0] = 'X';
    chr_parse_error(bad_chr, sizeof bad_chr, &chr, RVN_SAVE_ERR_FORMAT);
    bad_chr[0] = chr_bytes[0];
    for (uint8_t version = 14; version <= 16; version += 2) {
        bad_chr[4] = version;
        bad_sav[0x1c] = version;
        chr_parse_error(bad_chr, sizeof bad_chr, &chr, RVN_SAVE_ERR_UNSUPPORTED);
        sav_parse_error(bad_sav, sizeof bad_sav, &sav, RVN_SAVE_ERR_UNSUPPORTED);
    }
    bad_chr[4] = chr_bytes[4];
    bad_sav[0x1c] = sav_bytes[0x1c];
    bad_chr[0x19] = 0x80;
    bad_sav[0x86] = 0x80;
    chr_parse_error(bad_chr, sizeof bad_chr, &chr, RVN_SAVE_ERR_FORMAT);
    sav_parse_error(bad_sav, sizeof bad_sav, &sav, RVN_SAVE_ERR_FORMAT);
    bad_sav[0x86] = sav_bytes[0x86];
    bad_sav[0x25] = 'x';
    sav_parse_error(bad_sav, sizeof bad_sav, &sav, RVN_SAVE_ERR_FORMAT);
    bad_sav[0x25] = 0;
    const uint8_t invalid_module_bytes[] = {0x80, 0x07};
    char first_module_byte = sav.module_name[0];
    for (size_t i = 0; i < sizeof invalid_module_bytes; ++i) {
        bad_sav[0x20] = invalid_module_bytes[i];
        sav_parse_error(bad_sav, sizeof bad_sav, &sav, RVN_SAVE_ERR_FORMAT);
        memcpy(sav.module_name, &invalid_module_bytes[i], 1);
        sav_write_error(&sav, RVN_SAVE_ERR_FORMAT);
        sav.module_name[0] = first_module_byte;
    }
    bad_sav[0x20] = sav_bytes[0x20];
    bad_sav[0x82] = 1; /* 65,537 variables in little-endian order. */
    sav_parse_error(bad_sav, sizeof bad_sav, &sav, RVN_SAVE_ERR_LIMIT);

    chr_write_error(NULL, RVN_SAVE_ERR_ARG);
    sav_write_error(NULL, RVN_SAVE_ERR_ARG);
    CHECK(rvn_chr_write(&chr, NULL, &len) == RVN_SAVE_ERR_ARG && len == 123);
    CHECK(rvn_sav_write(&sav, NULL, &len) == RVN_SAVE_ERR_ARG && len == 123);
    CHECK(rvn_chr_write(&chr, &out, NULL) == RVN_SAVE_ERR_ARG && out == &sentinel);
    CHECK(rvn_sav_write(&sav, &out, NULL) == RVN_SAVE_ERR_ARG && out == &sentinel);

    chr.name[1] = '\0';
    chr_write_error(&chr, RVN_SAVE_ERR_FORMAT);
    sav.module_name[5] = 'x';
    sav_write_error(&sav, RVN_SAVE_ERR_FORMAT);
    sav.module_name[5] = '\0';
    sav.vars[0].name[1] = '\0';
    sav_write_error(&sav, RVN_SAVE_ERR_FORMAT);
    sav.var_count = RVN_SAV_MAX_VARS + 1u;
    sav_write_error(&sav, RVN_SAVE_ERR_LIMIT);

    rvn_chr_free(&chr);
    rvn_sav_free(&sav);
}

static unsigned char ascii_lower(unsigned char c)
{
    if (c >= 0x41u && c <= 0x5au)
        return (unsigned char)(c + 0x20u);
    return c;
}

static int equal_folded(const char *a, const char *b)
{
    while (*a && ascii_lower((unsigned char)*a) == ascii_lower((unsigned char)*b)) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static void owner_corpus(const char *root)
{
    static const char *const sources[] = {
        "Modules/Ahkuilon.rvm",
        "Modules/Deathmatch1.rvm", "Modules/Deathmatch2.rvm", "Modules/Deathmatch3.rvm",
        "Modules/Deathmatch4.rvm", "Modules/Deathmatch5.rvm", "Modules/Deathmatch6.rvm",
        "Modules/Demo",
    };
    struct rvn_vfs *vfs = malloc(sizeof *vfs);
    size_t chrs = 0, savs = 0;
    int ahkuilon_save = 0, demo_save = 0;
    int seen_burke = 0, seen_kate = 0;

    CHECK(vfs);
    for (size_t i = 0; i < sizeof sources / sizeof sources[0]; ++i) {
        int demo = i + 1 == sizeof sources / sizeof sources[0];
        size_t cap = strlen(root) + strlen(sources[i]) + 2;
        char *path = malloc(cap);
        CHECK(path);
        snprintf(path, cap, "%s/%s", root, sources[i]);

        rvn_vfs_init(vfs);
        enum rvn_vfs_err err = demo ? rvn_vfs_mount_dir(vfs, path)
                                   : rvn_vfs_mount_zip(vfs, path);
        CHECK(err == RVN_VFS_OK);
        free(path);

        struct rvn_vfs_entry_info *entries = NULL;
        size_t count = 0;
        CHECK(rvn_vfs_list(vfs, "", &entries, &count) == RVN_VFS_OK);
        for (size_t j = 0; j < count; ++j) {
            const char *file = entries[j].path;
            const char *ext = strrchr(file, '.');
            int character = ext && equal_folded(ext, ".chr");
            if (!character && !(ext && equal_folded(ext, ".sav")))
                continue;

            uint8_t *buf = NULL;
            size_t len = 0;
            CHECK(rvn_vfs_read(vfs, file, RVN_SAVE_MAX_BYTES, &buf, &len) == RVN_VFS_OK);
            if (character) {
                struct rvn_chr chr = {0};
                int32_t hlt, fat, man, lev, strn;
                char anim[256];
                chr_round_trip(buf, len, &chr);
                CHECK(rvn_chr_stat_count(&chr) == 90u);
                CHECK(rvn_chr_find_stat(&chr, "HLT", &hlt) && hlt > 0);
                CHECK(rvn_chr_find_stat(&chr, "FAT", &fat));
                CHECK(rvn_chr_find_stat(&chr, "MAN", &man));
                CHECK(rvn_chr_find_stat(&chr, "LEV", &lev));
                CHECK(rvn_chr_find_stat(&chr, "STRN", &strn));
                CHECK(rvn_chr_anim_state(&chr, anim, sizeof anim) && anim[0] != '\0');
                const char *base = strrchr(file, '/');
                base = base ? base + 1 : file;
                if (equal_folded(base, "Burke.chr")) {
                    CHECK(hlt == 250 && lev == 5 && strn == 28);
                    seen_burke = 1;
                }
                if (equal_folded(base, "Kate.chr")) {
                    CHECK(hlt == 220 && man == 170);
                    seen_kate = 1;
                }
                rvn_chr_free(&chr);
                ++chrs;
            } else {
                struct rvn_sav sav = {0};
                sav_round_trip(buf, len, &sav);
                owner_player(&sav, demo);
                const char *base = strrchr(file, '/');
                CHECK(equal_folded(base ? base + 1 : file, "newgame.sav"));
                if (i == 0) {
                    CHECK(len == 2396 && sav.var_count == 82);
                    CHECK(strcmp(sav.module_name, "ahkuilon") == 0);
                    check_sav_renames(&sav);
                    ++ahkuilon_save;
                } else {
                    CHECK(demo && len == 3686 && sav.var_count == 61);
                    CHECK(sav.module_name[0] == '\0');
                    ++demo_save;
                }

                char flipped[RVN_CHR_MAX_NAME + 1];
                const struct rvn_sav_var *first = &sav.vars[0];
                for (size_t k = 0; k < first->name_len; ++k) {
                    unsigned char c = (unsigned char)first->name[k];
                    flipped[k] = (char)(islower(c) ? toupper(c) : tolower(c));
                }
                flipped[first->name_len] = '\0';
                CHECK(rvn_sav_find_var(&sav, flipped) == first);
                rvn_sav_free(&sav);
                ++savs;
            }
            free(buf);
        }
        free(entries);
        rvn_vfs_destroy(vfs);
    }
    CHECK(chrs == 24 && savs == 2);
    CHECK(ahkuilon_save == 1 && demo_save == 1);
    CHECK(seen_burke && seen_kate);
    free(vfs);
}

int main(int argc, char **argv)
{
    synthetic();
    synthetic_builders();
    synthetic_sav_rename();
    synthetic_chr_stats();
    adversarial();
    const char *owner = getenv("RVN_OWNER_DIR");
    if ((!owner || !*owner) && argc > 1)
        owner = argv[1];
    if (owner && *owner)
        owner_corpus(owner);
    return EXIT_SUCCESS;
}
