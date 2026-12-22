/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_UI_LOCALE_H
#define RVN_UI_LOCALE_H

#include <stddef.h>
#include <stdint.h>

struct rvn_vfs;

#define RVN_LOCALE_MAX_BYTES (2u * 1024u * 1024u)
#define RVN_LOCALE_MAX_ENTRIES 16384u

struct rvn_locale_entry {
    char *key;
    char *val;
};

struct rvn_locale {
    struct rvn_locale_entry *entries;
    uint32_t count, cap;
};

/* Initialize an empty locale. */
void rvn_locale_init(struct rvn_locale *loc);

/* Release the locale's entries. */
void rvn_locale_free(struct rvn_locale *loc);

/* Load locale entries from a memory buffer. */
int rvn_locale_load_mem(struct rvn_locale *loc, const uint8_t *buf, size_t len);

/* Load locale entries from a VFS path. */
int rvn_locale_load_vfs(struct rvn_locale *loc, const struct rvn_vfs *vfs, const char *path);

/* Look up the value associated with a key. */
const char *rvn_locale_get(const struct rvn_locale *loc, const char *key);

/* Return the number of loaded entries. */
uint32_t rvn_locale_count(const struct rvn_locale *loc);

/* Return a digest of the locale entries. */
uint64_t rvn_locale_digest(const struct rvn_locale *loc);

#endif /* RVN_UI_LOCALE_H */
