/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_FMT_SAVE_H
#define RVN_FMT_SAVE_H

#include <stddef.h>
#include <stdint.h>

#define RVN_SAVE_MAX_BYTES (16u * 1024u * 1024u)
#define RVN_SAV_MAX_VARS 65536u
#define RVN_CHR_MAX_NAME 255u
#define RVN_CHR_MAX_STATS 255u
#define RVN_SAV_MODULE_CAP 96u
#define RVN_SAVE_VERSION 15u

enum rvn_save_err {
    RVN_SAVE_OK = 0,
    RVN_SAVE_ERR_ARG,
    RVN_SAVE_ERR_FORMAT,
    RVN_SAVE_ERR_UNSUPPORTED,
    RVN_SAVE_ERR_LIMIT,
    RVN_SAVE_ERR_OOM
};

struct rvn_chr {
    uint32_t version;
    uint16_t hdr_u16[4];
    uint16_t body_size;
    uint16_t primary_size;
    uint8_t pre[3];
    uint8_t name_len;
    char name[256];
    uint32_t obj_flags;
    int32_t x, y, z;
    uint8_t *tail;
    size_t tail_len;
};

struct rvn_chr_stat {
    char tag[5];
    int32_t value;
};

struct rvn_sav_var {
    uint8_t name_len;
    char name[256];
    int32_t value;
};

struct rvn_sav {
    uint32_t flags_or_seed;
    uint8_t reserved0[20];
    uint32_t slot_or_mode;
    uint32_t version;
    char module_name[RVN_SAV_MODULE_CAP];
    uint32_t var_count;
    struct rvn_sav_var *vars;
    uint8_t *tail;
    size_t tail_len;
};

const char *rvn_save_strerror(enum rvn_save_err err);

void rvn_chr_init(struct rvn_chr *c);
void rvn_chr_free(struct rvn_chr *c);
/* Initialize out before first use. Success replaces its owned data. */
enum rvn_save_err rvn_chr_parse(const uint8_t *buf, size_t len, struct rvn_chr *out);
/* Caller frees *out on success; outputs untouched on error. */
enum rvn_save_err rvn_chr_write(const struct rvn_chr *c, uint8_t **out, size_t *out_len);
uint64_t rvn_chr_hash(const struct rvn_chr *c);

/* Inspect the validated stat table in tail. Failed reads leave outputs untouched. */
uint32_t rvn_chr_stat_count(const struct rvn_chr *c);
int rvn_chr_stat_at(const struct rvn_chr *c, uint32_t idx, struct rvn_chr_stat *out);
int rvn_chr_find_stat(const struct rvn_chr *c, const char *tag, int32_t *out_value);
/* Replace the first matching value in tail. Tag lookups are ASCII case-insensitive. */
int rvn_chr_set_stat(struct rvn_chr *c, const char *tag, int32_t value);
int rvn_chr_anim_state(const struct rvn_chr *c, char *out, size_t cap);

void rvn_sav_init(struct rvn_sav *s);
void rvn_sav_free(struct rvn_sav *s);
/* Initialize out before first use. Success replaces its owned data. */
enum rvn_save_err rvn_sav_parse(const uint8_t *buf, size_t len, struct rvn_sav *out);
/* Caller frees *out on success; outputs untouched on error. */
enum rvn_save_err rvn_sav_write(const struct rvn_sav *s, uint8_t **out, size_t *out_len);
uint64_t rvn_sav_hash(const struct rvn_sav *s);
const struct rvn_sav_var *rvn_sav_find_var(const struct rvn_sav *s, const char *name);

#endif /* RVN_FMT_SAVE_H */
