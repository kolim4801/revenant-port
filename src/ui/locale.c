/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "ui/locale.h"
#include "core/core.h"
#include "vfs/vfs.h"

#include <stdlib.h>
#include <string.h>

static unsigned char fold_ascii(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static int ci_cmp(const char *a, const char *b)
{
    while (*a && fold_ascii((unsigned char)*a) == fold_ascii((unsigned char)*b)) {
        ++a;
        ++b;
    }
    return (int)fold_ascii((unsigned char)*a) - (int)fold_ascii((unsigned char)*b);
}

static int cmp_entry(const void *a, const void *b)
{
    const struct rvn_locale_entry *left = a;
    const struct rvn_locale_entry *right = b;
    return ci_cmp(left->key, right->key);
}

static int is_ident_char(unsigned char c)
{
    c = fold_ascii(c);
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

static void skip_ws_comments(const char *s, size_t len, size_t *pos)
{
    while (*pos < len) {
        char c = s[*pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            ++*pos;
        } else if (c == '/' && len - *pos >= 2 && s[*pos + 1] == '/') {
            *pos += 2;
            while (*pos < len && s[*pos] != '\r' && s[*pos] != '\n')
                ++*pos;
        } else {
            break;
        }
    }
}

static int append_byte(char **buf, size_t *len, size_t *cap, char ch)
{
    if (*len == *cap) {
        if (*cap > SIZE_MAX / 2)
            return -1;
        size_t next_cap = *cap ? *cap * 2 : 64;
        char *next = realloc(*buf, next_cap);
        if (!next)
            return -1;
        *buf = next;
        *cap = next_cap;
    }
    (*buf)[(*len)++] = ch;
    return 0;
}

static int append_quoted(const char *s, size_t len, size_t *pos,
                         char **val, size_t *vlen, size_t *vcap)
{
    if (*pos >= len || s[*pos] != '"')
        return -1;
    ++*pos;
    while (*pos < len) {
        char c = s[(*pos)++];
        if (c == '"')
            return 0;
        if (c == '\\') {
            if (*pos == len)
                return -1;
            c = s[(*pos)++];
            switch (c) {
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            }
        }
        if (c == '\0' || append_byte(val, vlen, vcap, c) < 0)
            return -1;
    }
    return -1;
}

/* key must be NUL-terminated. On failure the caller retains val_owned. */
static int upsert_entry(struct rvn_locale *loc, uint32_t sorted_prefix,
                        const char *key, size_t klen, char *val_owned)
{
    struct rvn_locale_entry *entry = NULL;
    if (sorted_prefix) {
        struct rvn_locale_entry needle = { .key = (char *)key };
        entry = bsearch(&needle, loc->entries, sorted_prefix,
                        sizeof(*loc->entries), cmp_entry);
    }
    for (uint32_t i = sorted_prefix; !entry && i < loc->count; ++i) {
        if (ci_cmp(key, loc->entries[i].key) == 0)
            entry = &loc->entries[i];
    }
    if (entry) {
        free(entry->val);
        entry->val = val_owned;
        return 0;
    }
    if (loc->count >= RVN_LOCALE_MAX_ENTRIES || klen == SIZE_MAX)
        return -1;
    if (loc->count == loc->cap) {
        uint32_t cap = loc->cap ? loc->cap * 2 : 64;
        struct rvn_locale_entry *entries = realloc(loc->entries, cap * sizeof(*entries));
        if (!entries)
            return -1;
        loc->entries = entries;
        loc->cap = cap;
    }
    char *kdup = malloc(klen + 1);
    if (!kdup)
        return -1;
    memcpy(kdup, key, klen);
    kdup[klen] = '\0';
    loc->entries[loc->count++] = (struct rvn_locale_entry){ kdup, val_owned };
    return 0;
}

void rvn_locale_init(struct rvn_locale *loc)
{
    *loc = (struct rvn_locale){0};
}

void rvn_locale_free(struct rvn_locale *loc)
{
    for (uint32_t i = 0; i < loc->count; ++i) {
        free(loc->entries[i].key);
        free(loc->entries[i].val);
    }
    free(loc->entries);
    rvn_locale_init(loc);
}

int rvn_locale_load_mem(struct rvn_locale *loc, const uint8_t *buf, size_t len)
{
    if (!loc || !buf || len > RVN_LOCALE_MAX_BYTES)
        return -1;

    struct rvn_locale staged;
    rvn_locale_init(&staged);
    const char *text = (const char *)buf;
    size_t pos = 0;
    char *val = NULL;
    int result = -1;

    for (;;) {
        skip_ws_comments(text, len, &pos);
        if (pos >= len)
            break;

        size_t start = pos;
        while (pos < len && is_ident_char((unsigned char)text[pos]))
            ++pos;
        size_t klen = pos - start;
        char key[128];
        if (klen == 0 || klen >= sizeof key)
            goto done;
        memcpy(key, text + start, klen);
        key[klen] = '\0';

        skip_ws_comments(text, len, &pos);
        size_t vlen = 0, vcap = 0;
        for (;;) {
            if (append_quoted(text, len, &pos, &val, &vlen, &vcap) < 0)
                goto done;
            while (pos < len && (text[pos] == ' ' || text[pos] == '\t'))
                ++pos;
            int continued = pos < len && text[pos] == '\\';
            if (continued) {
                ++pos;
                while (pos < len && (text[pos] == ' ' || text[pos] == '\t'))
                    ++pos;
                if (pos < len && text[pos] == '\r')
                    ++pos;
                if (pos >= len || text[pos] != '\n')
                    goto done;
                ++pos;
            }
            skip_ws_comments(text, len, &pos);
            if (pos >= len || text[pos] != '"') {
                if (continued)
                    goto done;
                break;
            }
        }

        if (append_byte(&val, &vlen, &vcap, '\0') < 0 ||
            upsert_entry(&staged, 0, key, klen, val) < 0)
            goto done;
        val = NULL;
    }
    uint32_t orig_count = loc->count;
    uint32_t added = 0;
    for (uint32_t i = 0; i < staged.count; ++i) {
        if (!orig_count || !bsearch(&staged.entries[i], loc->entries, orig_count,
                                    sizeof *loc->entries, cmp_entry))
            ++added;
    }
    if (added > RVN_LOCALE_MAX_ENTRIES - loc->count)
        goto done;

    uint32_t needed = loc->count + added;
    if (needed > loc->cap) {
        struct rvn_locale_entry *entries = realloc(loc->entries, needed * sizeof *entries);
        if (!entries)
            goto done;
        loc->entries = entries;
        loc->cap = needed;
    }

    for (uint32_t i = 0; i < staged.count; ++i) {
        struct rvn_locale_entry e = staged.entries[i];
        struct rvn_locale_entry *match = orig_count
            ? bsearch(&e, loc->entries, orig_count, sizeof *loc->entries, cmp_entry)
            : NULL;
        if (match) {
            free(match->val);
            match->val = e.val;
            free(e.key);
        } else {
            loc->entries[loc->count++] = e;
        }
    }
    staged.count = 0;
    if (loc->count > 1)
        qsort(loc->entries, loc->count, sizeof *loc->entries, cmp_entry);
    result = 0;

done:
    free(val);
    rvn_locale_free(&staged);
    return result;
}

int rvn_locale_load_vfs(struct rvn_locale *loc, const struct rvn_vfs *vfs, const char *path)
{
    uint8_t *buf;
    size_t len;
    if (!loc || !vfs || !path ||
        rvn_vfs_read(vfs, path, RVN_LOCALE_MAX_BYTES, &buf, &len) != RVN_VFS_OK)
        return -1;

    int result = rvn_locale_load_mem(loc, buf, len);
    free(buf);
    return result;
}

const char *rvn_locale_get(const struct rvn_locale *loc, const char *key)
{
    if (!loc || !key || !*key || loc->count == 0)
        return NULL;

    struct rvn_locale_entry needle = { .key = (char *)key };
    const struct rvn_locale_entry *found =
        bsearch(&needle, loc->entries, loc->count, sizeof *loc->entries, cmp_entry);
    return found ? found->val : NULL;
}

uint32_t rvn_locale_count(const struct rvn_locale *loc)
{
    return loc ? loc->count : 0u;
}

uint64_t rvn_locale_digest(const struct rvn_locale *loc)
{
    if (!loc)
        return 0;

    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_u32(&hash, loc->count);
    for (uint32_t i = 0; i < loc->count; ++i) {
        const struct rvn_locale_entry *entry = &loc->entries[i];
        size_t klen = strlen(entry->key);
        size_t vlen = strlen(entry->val);
        rvn_hash_u32(&hash, (uint32_t)klen);
        rvn_hash_bytes(&hash, entry->key, klen);
        rvn_hash_u32(&hash, (uint32_t)vlen);
        rvn_hash_bytes(&hash, entry->val, vlen);
    }
    return rvn_hash_digest(&hash);
}
