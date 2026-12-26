/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "save.h"
#include "core/core.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

static uint16_t read_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)p[1] << 8);
}

static uint32_t read_u32(const uint8_t *p)
{
    return (uint32_t)read_u16(p) | (uint32_t)read_u16(p + 2) << 16;
}

static int32_t read_i32(const uint8_t *p)
{
    uint32_t value = read_u32(p);
    if (value <= INT32_MAX)
        return (int32_t)value;
    return -1 - (int32_t)(UINT32_MAX - value);
}

static void write_u16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void write_u32(uint8_t *p, uint32_t value)
{
    write_u16(p, (uint16_t)value);
    write_u16(p + 2, (uint16_t)(value >> 16));
}

static enum rvn_save_err decode_name(char *dst, const uint8_t *src, size_t len)
{
    dst[len] = '\0';
    for (size_t i = 0; i < len; ++i) {
        uint8_t byte = src[i] ^ 0x80u;
        if (byte == 0)
            return RVN_SAVE_ERR_FORMAT;
        memcpy(dst + i, &byte, 1);
    }
    return RVN_SAVE_OK;
}

static bool valid_name(const char *src, size_t len)
{
    return src[len] == '\0' && memchr(src, '\0', len) == NULL;
}

static void encode_name(uint8_t *dst, const char *src, size_t len)
{
    for (size_t i = 0; i < len; ++i)
        dst[i] = (uint8_t)((unsigned char)src[i] ^ 0x80u);
}

static bool valid_module_name(const char *name)
{
    const char *nul = memchr(name, '\0', RVN_SAV_MODULE_CAP);
    if (!nul)
        return false;
    for (const char *p = name; p < nul; ++p) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20u || c > 0x7eu)
            return false;
    }
    for (const char *p = nul + 1; p < name + RVN_SAV_MODULE_CAP; ++p) {
        if (*p != '\0')
            return false;
    }
    return true;
}

static unsigned char ascii_lower(unsigned char c)
{
    if (c >= 0x41u && c <= 0x5au)
        return (unsigned char)(c + 0x20u);
    return c;
}

static bool ascii_equal(const char *a, const char *b)
{
    while (ascii_lower((unsigned char)*a) == ascii_lower((unsigned char)*b)) {
        if (*a == '\0')
            return true;
        ++a;
        ++b;
    }
    return false;
}

static enum rvn_save_err copy_tail(uint8_t **tail, const uint8_t *src, size_t len)
{
    if (len == 0)
        return RVN_SAVE_OK;
    *tail = malloc(len);
    if (!*tail)
        return RVN_SAVE_ERR_OOM;
    memcpy(*tail, src, len);
    return RVN_SAVE_OK;
}

const char *rvn_save_strerror(enum rvn_save_err err)
{
    switch (err) {
    case RVN_SAVE_OK: return "success";
    case RVN_SAVE_ERR_ARG: return "invalid argument";
    case RVN_SAVE_ERR_FORMAT: return "invalid save format";
    case RVN_SAVE_ERR_UNSUPPORTED: return "unsupported save version";
    case RVN_SAVE_ERR_LIMIT: return "save limit exceeded";
    case RVN_SAVE_ERR_OOM: return "out of memory";
    }
    return "unknown save error";
}

void rvn_chr_init(struct rvn_chr *c)
{
    if (c)
        *c = (struct rvn_chr){0};
}

void rvn_chr_free(struct rvn_chr *c)
{
    if (c) {
        free(c->tail);
        rvn_chr_init(c);
    }
}

void rvn_sav_init(struct rvn_sav *s)
{
    if (s)
        *s = (struct rvn_sav){0};
}

void rvn_sav_free(struct rvn_sav *s)
{
    if (s) {
        free(s->vars);
        free(s->tail);
        rvn_sav_init(s);
    }
}

enum rvn_save_err rvn_chr_parse(const uint8_t *buf, size_t len, struct rvn_chr *out)
{
    if (!buf || !out)
        return RVN_SAVE_ERR_ARG;
    if (len > RVN_SAVE_MAX_BYTES)
        return RVN_SAVE_ERR_LIMIT;
    if (len < 40u || memcmp(buf, "PLYR", 4) != 0)
        return RVN_SAVE_ERR_FORMAT;

    struct rvn_chr tmp = {0};
    tmp.version = read_u32(buf + 4);
    if (tmp.version != RVN_SAVE_VERSION)
        return RVN_SAVE_ERR_UNSUPPORTED;

    for (size_t i = 0; i < 4; ++i)
        tmp.hdr_u16[i] = read_u16(buf + 8 + 2 * i);
    tmp.body_size = read_u16(buf + 16);
    tmp.primary_size = read_u16(buf + 18);
    memcpy(tmp.pre, buf + 20, sizeof tmp.pre);
    tmp.name_len = buf[23];

    size_t fields_at = 24u + tmp.name_len;
    size_t tail_at = fields_at + 16u;
    if (tmp.body_size != len - 20u || tail_at > len ||
        tmp.primary_size < tail_at - 20u || tmp.primary_size > tmp.body_size)
        return RVN_SAVE_ERR_FORMAT;

    enum rvn_save_err err = decode_name(tmp.name, buf + 24, tmp.name_len);
    if (err != RVN_SAVE_OK)
        return err;

    tmp.obj_flags = read_u32(buf + fields_at);
    tmp.x = read_i32(buf + fields_at + 4);
    tmp.y = read_i32(buf + fields_at + 8);
    tmp.z = read_i32(buf + fields_at + 12);
    tmp.tail_len = len - tail_at;
    err = copy_tail(&tmp.tail, buf + tail_at, tmp.tail_len);
    if (err != RVN_SAVE_OK)
        return err;

    rvn_chr_free(out);
    *out = tmp;
    return RVN_SAVE_OK;
}

enum rvn_save_err rvn_chr_write(const struct rvn_chr *c, uint8_t **out, size_t *out_len)
{
    if (!c || !out || !out_len)
        return RVN_SAVE_ERR_ARG;
    if (c->version != RVN_SAVE_VERSION)
        return RVN_SAVE_ERR_UNSUPPORTED;
    if (c->tail_len && !c->tail)
        return RVN_SAVE_ERR_ARG;

    size_t min_body = 20u + c->name_len;
    if (c->body_size < min_body || c->tail_len != c->body_size - min_body ||
        c->primary_size < min_body || c->primary_size > c->body_size ||
        !valid_name(c->name, c->name_len))
        return RVN_SAVE_ERR_FORMAT;

    size_t len = 20u + (size_t)c->body_size;
    if (len > RVN_SAVE_MAX_BYTES)
        return RVN_SAVE_ERR_LIMIT;
    uint8_t *buf = malloc(len);
    if (!buf)
        return RVN_SAVE_ERR_OOM;

    memcpy(buf, "PLYR", 4);
    write_u32(buf + 4, c->version);
    for (size_t i = 0; i < 4; ++i)
        write_u16(buf + 8 + 2 * i, c->hdr_u16[i]);
    write_u16(buf + 16, c->body_size);
    write_u16(buf + 18, c->primary_size);
    memcpy(buf + 20, c->pre, sizeof c->pre);
    buf[23] = c->name_len;
    encode_name(buf + 24, c->name, c->name_len);

    uint8_t *fields = buf + 24u + c->name_len;
    write_u32(fields, c->obj_flags);
    write_u32(fields + 4, (uint32_t)c->x);
    write_u32(fields + 8, (uint32_t)c->y);
    write_u32(fields + 12, (uint32_t)c->z);
    if (c->tail_len)
        memcpy(fields + 16, c->tail, c->tail_len);

    *out = buf;
    *out_len = len;
    return RVN_SAVE_OK;
}

enum {
    CHR_STAT_COUNT_AT = 36,
    CHR_STATS_AT = 37,
    CHR_STAT_TAG_AT = 4,
    CHR_STAT_SIZE = 8
};

static bool chr_decode_stat_tag(const uint8_t *src, char tag[5])
{
    bool padded = false;
    for (size_t i = 0; i < 4; ++i) {
        uint8_t byte = src[i] ^ 0x80u;
        if (byte == 0) {
            if (i == 0)
                return false;
            padded = true;
        } else if (padded || !((byte >= 0x41u && byte <= 0x5au) ||
                               (byte >= 0x30u && byte <= 0x39u))) {
            return false;
        }
        tag[i] = (char)byte;
    }
    tag[4] = '\0';
    return true;
}

static bool chr_stat_table(const struct rvn_chr *c, uint32_t *count)
{
    if (!c || !c->tail || c->tail_len < CHR_STATS_AT)
        return false;
    uint32_t n = c->tail[CHR_STAT_COUNT_AT];
    if (n > (c->tail_len - CHR_STATS_AT) / CHR_STAT_SIZE)
        return false;

    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t *entry = c->tail + CHR_STATS_AT + i * CHR_STAT_SIZE;
        char tag[5];
        if (!chr_decode_stat_tag(entry + CHR_STAT_TAG_AT, tag))
            return false;
    }
    *count = n;
    return true;
}

uint32_t rvn_chr_stat_count(const struct rvn_chr *c)
{
    uint32_t count;
    return chr_stat_table(c, &count) ? count : 0;
}

int rvn_chr_stat_at(const struct rvn_chr *c, uint32_t idx, struct rvn_chr_stat *out)
{
    if (!out || idx >= rvn_chr_stat_count(c))
        return 0;
    const uint8_t *entry = c->tail + CHR_STATS_AT + idx * CHR_STAT_SIZE;
    chr_decode_stat_tag(entry + CHR_STAT_TAG_AT, out->tag);
    out->value = read_i32(entry);
    return 1;
}

static size_t chr_find_stat_offset(const struct rvn_chr *c, const char *tag)
{
    if (!tag || !*tag)
        return 0;
    uint32_t count = rvn_chr_stat_count(c);
    for (uint32_t i = 0; i < count; ++i) {
        size_t off = CHR_STATS_AT + i * CHR_STAT_SIZE;
        char decoded[5];
        chr_decode_stat_tag(c->tail + off + CHR_STAT_TAG_AT, decoded);
        if (ascii_equal(decoded, tag))
            return off;
    }
    return 0;
}

int rvn_chr_find_stat(const struct rvn_chr *c, const char *tag, int32_t *out_value)
{
    if (!out_value)
        return 0;
    size_t off = chr_find_stat_offset(c, tag);
    if (!off)
        return 0;
    *out_value = read_i32(c->tail + off);
    return 1;
}

int rvn_chr_set_stat(struct rvn_chr *c, const char *tag, int32_t value)
{
    size_t off = chr_find_stat_offset(c, tag);
    if (!off)
        return 0;
    write_u32(c->tail + off, (uint32_t)value);
    return 1;
}

int rvn_chr_anim_state(const struct rvn_chr *c, char *out, size_t cap)
{
    uint32_t count;
    if (!out || !chr_stat_table(c, &count))
        return 0;
    size_t off = CHR_STATS_AT + count * CHR_STAT_SIZE;
    size_t remaining = c->tail_len - off;
    const uint8_t *anim = c->tail + off;
    if (remaining < 2 || anim[0] != 1)
        return 0;

    size_t len = anim[1];
    if (len >= cap || len > remaining - 2)
        return 0;
    for (size_t i = 0; i < len; ++i) {
        if (anim[2 + i] < 0x20u || anim[2 + i] > 0x7eu)
            return 0;
    }
    memmove(out, anim + 2, len);
    out[len] = '\0';
    return 1;
}

enum { SAV_HEADER_SIZE = 0x84, SAV_VAR_FIXED_SIZE = 5 };

enum rvn_save_err rvn_sav_parse(const uint8_t *buf, size_t len, struct rvn_sav *out)
{
    if (!buf || !out)
        return RVN_SAVE_ERR_ARG;
    if (len > RVN_SAVE_MAX_BYTES)
        return RVN_SAVE_ERR_LIMIT;
    if (len < SAV_HEADER_SIZE)
        return RVN_SAVE_ERR_FORMAT;

    struct rvn_sav tmp = {0};
    tmp.version = read_u32(buf + 28);
    if (tmp.version != RVN_SAVE_VERSION)
        return RVN_SAVE_ERR_UNSUPPORTED;
    if (!valid_module_name((const char *)buf + 32))
        return RVN_SAVE_ERR_FORMAT;
    tmp.var_count = read_u32(buf + 128);
    if (tmp.var_count > RVN_SAV_MAX_VARS)
        return RVN_SAVE_ERR_LIMIT;

    char name[RVN_CHR_MAX_NAME + 1u];
    size_t tail_at = SAV_HEADER_SIZE;
    for (uint32_t i = 0; i < tmp.var_count; ++i) {
        size_t remaining = len - tail_at;
        if (remaining < SAV_VAR_FIXED_SIZE)
            return RVN_SAVE_ERR_FORMAT;
        size_t name_len = buf[tail_at];
        size_t entry_size = SAV_VAR_FIXED_SIZE + name_len;
        if (entry_size > remaining)
            return RVN_SAVE_ERR_FORMAT;
        enum rvn_save_err err = decode_name(name, buf + tail_at + 1, name_len);
        if (err != RVN_SAVE_OK)
            return err;
        tail_at += entry_size;
    }

    if (tmp.var_count) {
        tmp.vars = calloc(tmp.var_count, sizeof *tmp.vars);
        if (!tmp.vars)
            return RVN_SAVE_ERR_OOM;
    }
    tmp.tail_len = len - tail_at;
    enum rvn_save_err err = copy_tail(&tmp.tail, buf + tail_at, tmp.tail_len);
    if (err != RVN_SAVE_OK) {
        rvn_sav_free(&tmp);
        return err;
    }

    tmp.flags_or_seed = read_u32(buf);
    memcpy(tmp.reserved0, buf + 4, sizeof tmp.reserved0);
    tmp.slot_or_mode = read_u32(buf + 24);
    memcpy(tmp.module_name, buf + 32, sizeof tmp.module_name);

    const uint8_t *entry = buf + SAV_HEADER_SIZE;
    for (uint32_t i = 0; i < tmp.var_count; ++i) {
        struct rvn_sav_var *var = &tmp.vars[i];
        var->name_len = entry[0];
        decode_name(var->name, entry + 1, var->name_len);
        var->value = read_i32(entry + 1u + var->name_len);
        entry += SAV_VAR_FIXED_SIZE + var->name_len;
    }

    rvn_sav_free(out);
    *out = tmp;
    return RVN_SAVE_OK;
}

enum rvn_save_err rvn_sav_write(const struct rvn_sav *s, uint8_t **out, size_t *out_len)
{
    if (!s || !out || !out_len)
        return RVN_SAVE_ERR_ARG;
    if (s->version != RVN_SAVE_VERSION)
        return RVN_SAVE_ERR_UNSUPPORTED;
    if (s->var_count > RVN_SAV_MAX_VARS)
        return RVN_SAVE_ERR_LIMIT;
    if ((s->var_count && !s->vars) || (s->tail_len && !s->tail))
        return RVN_SAVE_ERR_ARG;
    if (!valid_module_name(s->module_name))
        return RVN_SAVE_ERR_FORMAT;

    size_t len = SAV_HEADER_SIZE;
    for (uint32_t i = 0; i < s->var_count; ++i) {
        const struct rvn_sav_var *var = &s->vars[i];
        if (!valid_name(var->name, var->name_len))
            return RVN_SAVE_ERR_FORMAT;
        size_t entry_size = SAV_VAR_FIXED_SIZE + var->name_len;
        if (entry_size > RVN_SAVE_MAX_BYTES - len)
            return RVN_SAVE_ERR_LIMIT;
        len += entry_size;
    }
    if (s->tail_len > RVN_SAVE_MAX_BYTES - len)
        return RVN_SAVE_ERR_LIMIT;
    len += s->tail_len;

    uint8_t *buf = malloc(len);
    if (!buf)
        return RVN_SAVE_ERR_OOM;
    write_u32(buf, s->flags_or_seed);
    memcpy(buf + 4, s->reserved0, sizeof s->reserved0);
    write_u32(buf + 24, s->slot_or_mode);
    write_u32(buf + 28, s->version);
    memcpy(buf + 32, s->module_name, sizeof s->module_name);
    write_u32(buf + 128, s->var_count);

    uint8_t *entry = buf + SAV_HEADER_SIZE;
    for (uint32_t i = 0; i < s->var_count; ++i) {
        const struct rvn_sav_var *var = &s->vars[i];
        entry[0] = var->name_len;
        encode_name(entry + 1, var->name, var->name_len);
        write_u32(entry + 1u + var->name_len, (uint32_t)var->value);
        entry += SAV_VAR_FIXED_SIZE + var->name_len;
    }
    if (s->tail_len)
        memcpy(entry, s->tail, s->tail_len);

    *out = buf;
    *out_len = len;
    return RVN_SAVE_OK;
}

uint64_t rvn_chr_hash(const struct rvn_chr *c)
{
    if (!c || !valid_name(c->name, c->name_len) ||
        (c->tail_len && !c->tail) || c->tail_len > RVN_SAVE_MAX_BYTES)
        return 0;

    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_u32(&hash, c->version);
    for (size_t i = 0; i < 4; ++i)
        rvn_hash_u16(&hash, c->hdr_u16[i]);
    rvn_hash_u16(&hash, c->body_size);
    rvn_hash_u16(&hash, c->primary_size);
    rvn_hash_bytes(&hash, c->pre, sizeof c->pre);
    rvn_hash_bytes(&hash, &c->name_len, 1);
    rvn_hash_bytes(&hash, c->name, c->name_len);
    rvn_hash_u32(&hash, c->obj_flags);
    rvn_hash_u32(&hash, (uint32_t)c->x);
    rvn_hash_u32(&hash, (uint32_t)c->y);
    rvn_hash_u32(&hash, (uint32_t)c->z);
    rvn_hash_u64(&hash, c->tail_len);
    if (c->tail_len)
        rvn_hash_bytes(&hash, c->tail, c->tail_len);
    return rvn_hash_digest(&hash);
}

uint64_t rvn_sav_hash(const struct rvn_sav *s)
{
    if (!s || s->var_count > RVN_SAV_MAX_VARS || (s->var_count && !s->vars) ||
        (s->tail_len && !s->tail) || s->tail_len > RVN_SAVE_MAX_BYTES)
        return 0;
    if (!valid_module_name(s->module_name))
        return 0;

    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_u32(&hash, s->flags_or_seed);
    rvn_hash_bytes(&hash, s->reserved0, sizeof s->reserved0);
    rvn_hash_u32(&hash, s->slot_or_mode);
    rvn_hash_u32(&hash, s->version);
    size_t module_len = strlen(s->module_name);
    rvn_hash_u32(&hash, (uint32_t)module_len);
    rvn_hash_bytes(&hash, s->module_name, module_len);
    rvn_hash_u32(&hash, s->var_count);
    for (uint32_t i = 0; i < s->var_count; ++i) {
        const struct rvn_sav_var *var = &s->vars[i];
        if (!valid_name(var->name, var->name_len))
            return 0;
        rvn_hash_bytes(&hash, &var->name_len, 1);
        rvn_hash_bytes(&hash, var->name, var->name_len);
        rvn_hash_u32(&hash, (uint32_t)var->value);
    }
    rvn_hash_u64(&hash, s->tail_len);
    if (s->tail_len)
        rvn_hash_bytes(&hash, s->tail, s->tail_len);
    return rvn_hash_digest(&hash);
}

const struct rvn_sav_var *rvn_sav_find_var(const struct rvn_sav *s, const char *name)
{
    if (!s || !name || !s->vars || s->var_count > RVN_SAV_MAX_VARS)
        return NULL;
    for (uint32_t i = 0; i < s->var_count; ++i) {
        const struct rvn_sav_var *var = &s->vars[i];
        if (valid_name(var->name, var->name_len) && ascii_equal(var->name, name))
            return var;
    }
    return NULL;
}
