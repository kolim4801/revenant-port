/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_FMT_SMK_H
#define RVN_FMT_SMK_H

#include <stddef.h>
#include <stdint.h>
#include "fmt/media.h"

#define RVN_SMK_MAX_DIM 4096u
#define RVN_SMK_MAX_FRAMES 1000000u
#define RVN_SMK_MAX_TREES_BYTES (4u * 1024u * 1024u)
#define RVN_SMK_MAX_FRAME_BYTES (16u * 1024u * 1024u)
#define RVN_SMK_MAX_TREE_NODES 131072u

enum rvn_smk_err {
    RVN_SMK_OK = 0,
    RVN_SMK_ERR_ARG,
    RVN_SMK_ERR_IO,
    RVN_SMK_ERR_FORMAT,
    RVN_SMK_ERR_UNSUPPORTED,
    RVN_SMK_ERR_LIMIT,
    RVN_SMK_ERR_OOM,
    RVN_SMK_ERR_EOF
};

struct rvn_smk;

struct rvn_smk_audio_info {
    uint32_t sample_rate;
    uint8_t channels, bits, compressed, present;
};

const char *rvn_smk_strerror(enum rvn_smk_err err);
enum rvn_smk_err rvn_smk_open_file(const char *path, struct rvn_smk **out);
enum rvn_smk_err rvn_smk_open_mem(const uint8_t *buf, size_t len, struct rvn_smk **out);
void rvn_smk_close(struct rvn_smk **s);
void rvn_smk_get_info(const struct rvn_smk *s, struct rvn_smk_info *out);
int rvn_smk_get_audio_info(const struct rvn_smk *s, uint32_t track,
                           struct rvn_smk_audio_info *out);
uint32_t rvn_smk_frame_index(const struct rvn_smk *s);
enum rvn_smk_err rvn_smk_rewind(struct rvn_smk *s);
enum rvn_smk_err rvn_smk_next_frame(struct rvn_smk *s);
enum rvn_smk_err rvn_smk_copy_rgba(const struct rvn_smk *s, uint8_t *out_rgba,
                                   uint32_t out_w, uint32_t out_h);
const uint8_t *rvn_smk_audio_bytes(const struct rvn_smk *s, uint32_t track,
                                   size_t *out_len);
uint64_t rvn_smk_frame_digest(const struct rvn_smk *s);

#endif /* RVN_FMT_SMK_H */
