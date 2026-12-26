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

struct rvn_sav_player_info {
    size_t tail_off;
    uint16_t hdr_u16[4];
    uint16_t body_size, primary_size;
    uint8_t name_len;
    char name[256];
    uint32_t obj_flags;
    int32_t x, y, z;
    uint16_t face, level_id;
    size_t stat_table_off;
    uint8_t stat_count;
    size_t items_off;
};

const char *rvn_save_strerror(enum rvn_save_err err);

void rvn_chr_init(struct rvn_chr *c);
void rvn_chr_free(struct rvn_chr *c);
/* Initialize dst/out before first use. Success replaces its owned data. */
enum rvn_save_err rvn_chr_clone(const struct rvn_chr *src, struct rvn_chr *dst);
enum rvn_save_err rvn_chr_build_default(struct rvn_chr *out, const char *name,
                                       uint16_t archetype_id);
enum rvn_save_err rvn_chr_parse(const uint8_t *buf, size_t len, struct rvn_chr *out);
/* Caller frees *out on success; outputs untouched on error. */
enum rvn_save_err rvn_chr_write(const struct rvn_chr *c, uint8_t **out, size_t *out_len);
uint64_t rvn_chr_hash(const struct rvn_chr *c);

int rvn_chr_get_level_face(const struct rvn_chr *c, uint16_t *out_face, uint16_t *out_level);
int rvn_chr_set_pose(struct rvn_chr *c, int32_t level_id, int32_t x, int32_t y,
                     int32_t z, uint16_t face);
int rvn_chr_set_name(struct rvn_chr *c, const char *name);
int rvn_chr_set_tail_bytes(struct rvn_chr *c, size_t tail_off, size_t old_len,
                           const uint8_t *replacement, size_t new_len);

/* Inspect the validated stat table in tail. Failed reads leave outputs untouched. */
uint32_t rvn_chr_stat_count(const struct rvn_chr *c);
int rvn_chr_stat_at(const struct rvn_chr *c, uint32_t idx, struct rvn_chr_stat *out);
int rvn_chr_find_stat(const struct rvn_chr *c, const char *tag, int32_t *out_value);
/* Replace the first matching value in tail. Tag lookups are ASCII case-insensitive. */
int rvn_chr_set_stat(struct rvn_chr *c, const char *tag, int32_t value);
int rvn_chr_anim_state(const struct rvn_chr *c, char *out, size_t cap);

void rvn_sav_init(struct rvn_sav *s);
void rvn_sav_free(struct rvn_sav *s);
/* Initialize dst/out before first use. Success replaces its owned data. */
enum rvn_save_err rvn_sav_clone(const struct rvn_sav *src, struct rvn_sav *dst);
enum rvn_save_err rvn_sav_parse(const uint8_t *buf, size_t len, struct rvn_sav *out);
/* Caller frees *out on success; outputs untouched on error. */
enum rvn_save_err rvn_sav_write(const struct rvn_sav *s, uint8_t **out, size_t *out_len);
uint64_t rvn_sav_hash(const struct rvn_sav *s);
const struct rvn_sav_var *rvn_sav_find_var(const struct rvn_sav *s, const char *name);

int rvn_sav_inspect_player(const struct rvn_sav *s, struct rvn_sav_player_info *out);
int rvn_sav_player_find_stat(const struct rvn_sav *s, const char *tag, int32_t *out_value);
int rvn_sav_player_set_stat(struct rvn_sav *s, const char *tag, int32_t value);
int rvn_sav_player_set_name(struct rvn_sav *s, const char *name);
int rvn_sav_player_set_archetype(struct rvn_sav *s, uint16_t archetype_id);
/* body_tail_off is relative to the embedded player's tail, after the pose fields. */
int rvn_sav_player_set_tail_bytes(struct rvn_sav *s, size_t body_tail_off, size_t old_len,
                                  const uint8_t *replacement, size_t new_len);
int rvn_sav_player_set_pose(struct rvn_sav *s, int32_t level_id, int32_t x, int32_t y,
                            int32_t z, uint16_t face);
/* Replaces the owned tail on success. A NULL or empty hero_name omits the name. */
enum rvn_save_err rvn_sav_build_default_player_tail(struct rvn_sav *s, const char *hero_name,
                                                    int32_t level_id, int32_t x,
                                                    int32_t y, int32_t z, uint16_t face);

#endif /* RVN_FMT_SAVE_H */
