/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "fmt/smk.h"
#include "core/core.h"
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static inline uint16_t read_u16_le(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint32_t)p[1] << 8));
}

static inline uint32_t read_u32_le(const uint8_t *p)
{
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

struct smk_bs { const uint8_t *buf; size_t len, byte_pos; uint32_t bit_pos; int err; };

static inline void bs_init(struct smk_bs *bs, const uint8_t *buf, size_t len)
{
    *bs = (struct smk_bs){ .buf = buf, .len = len };
}

static inline uint32_t bs_get_bit(struct smk_bs *bs)
{
    if (bs->byte_pos >= bs->len) {
        bs->err = 1;
        return 0;
    }
    uint32_t bit = (bs->buf[bs->byte_pos] >> bs->bit_pos) & 1u;
    if (++bs->bit_pos == 8) {
        bs->bit_pos = 0;
        ++bs->byte_pos;
    }
    return bit;
}

static inline uint32_t bs_get_bits(struct smk_bs *bs, unsigned n)
{
    uint32_t value = 0;
    if (n > 32) {
        bs->err = 1;
        return 0;
    }
    for (unsigned i = 0; i < n && !bs->err; ++i)
        value |= bs_get_bit(bs) << i;
    return value;
}

struct smk_node8 { int32_t left, right; uint8_t val; };
struct smk_tree8 { struct smk_node8 *nodes; uint32_t count, cap; };
struct smk_node16 { int32_t left, right; uint16_t val; int8_t esc; };
struct smk_tree16 { struct smk_node16 *nodes; uint32_t count, cap; uint16_t last[3]; };

struct rvn_smk {
    FILE *fp;
    uint8_t *mem_buf;
    size_t mem_len;
    struct rvn_smk_info info;
    struct rvn_smk_audio_info audio[7];
    uint32_t audio_max[7], total_frames;
    uint32_t *frame_sizes;
    uint8_t *frame_types;
    uint64_t data_offset, cur_offset;
    uint32_t frame_idx;
    uint8_t broken;
    enum rvn_smk_err last_err;
    struct smk_tree16 trees[4];
    uint8_t palette[256][3];
    uint8_t *pixels, *audio_pcm[7];
    size_t audio_len[7], audio_cap[7];
    uint8_t *frame_buf;
    size_t frame_cap;
};

const char *rvn_smk_strerror(enum rvn_smk_err err)
{
    static const char *const messages[] = {
        "success", "invalid argument", "I/O error", "invalid Smacker format",
        "unsupported Smacker feature", "Smacker size limit exceeded", "out of memory",
        "end of stream",
    };
    unsigned index = (unsigned)err;
    return index < sizeof messages / sizeof messages[0] ?
           messages[index] : "unknown Smacker error";
}

static inline void tree8_free(struct smk_tree8 *t)
{
    free(t->nodes);
    *t = (struct smk_tree8){0};
}

static inline int32_t tree8_push(struct smk_tree8 *t, int32_t left, int32_t right,
                                 uint8_t val)
{
    if (t->count >= RVN_SMK_MAX_TREE_NODES)
        return -1;
    if (t->count == t->cap) {
        uint32_t cap = t->cap ? t->cap * 2u : 16u;
        if (cap > RVN_SMK_MAX_TREE_NODES)
            cap = RVN_SMK_MAX_TREE_NODES;
        struct smk_node8 *nodes = realloc(t->nodes, cap * sizeof *nodes);
        if (!nodes)
            return -1;
        t->nodes = nodes;
        t->cap = cap;
    }
    uint32_t idx = t->count++;
    t->nodes[idx] = (struct smk_node8){left, right, val};
    return (int32_t)idx;
}

static inline int32_t tree8_parse_rec(struct smk_tree8 *t, struct smk_bs *bs,
                                      unsigned depth)
{
    if (depth > 512u || bs->err)
        return -1;
    if (bs_get_bit(bs) == 0) {
        uint8_t val = (uint8_t)bs_get_bits(bs, 8);
        return bs->err ? -1 : tree8_push(t, -1, -1, val);
    }
    int32_t idx = tree8_push(t, 0, 0, 0);
    if (idx < 0)
        return -1;
    int32_t left = tree8_parse_rec(t, bs, depth + 1u);
    if (left < 0)
        return -1;
    int32_t right = tree8_parse_rec(t, bs, depth + 1u);
    if (right < 0)
        return -1;
    t->nodes[idx].left = left;
    t->nodes[idx].right = right;
    return idx;
}

static inline int tree8_parse(struct smk_tree8 *t, struct smk_bs *bs)
{
    tree8_free(t);
    uint32_t tag = bs_get_bit(bs);
    if (!bs->err) {
        if (tag == 0) {
            if (tree8_push(t, -1, -1, 0) == 0)
                return 0;
        } else if (tree8_parse_rec(t, bs, 0) == 0) {
            (void)bs_get_bit(bs);
            if (!bs->err)
                return 0;
        }
    }
    tree8_free(t);
    return -1;
}

static inline uint8_t tree8_decode(const struct smk_tree8 *t, struct smk_bs *bs)
{
    int32_t idx = 0;
    for (uint32_t steps = 0; steps <= t->count && !bs->err; ++steps) {
        if (idx < 0 || (uint32_t)idx >= t->count)
            break;
        const struct smk_node8 *n = &t->nodes[idx];
        if (n->left < 0)
            return n->val;
        idx = bs_get_bit(bs) ? n->right : n->left;
    }
    bs->err = 1;
    return 0;
}

static inline void tree16_free(struct smk_tree16 *t)
{
    free(t->nodes);
    *t = (struct smk_tree16){0};
}

static inline int32_t tree16_push(struct smk_tree16 *t, int32_t left, int32_t right,
                                  uint16_t val, int8_t esc)
{
    if (t->count >= RVN_SMK_MAX_TREE_NODES)
        return -1;
    if (t->count == t->cap) {
        uint32_t cap = t->cap ? t->cap * 2u : 16u;
        if (cap > RVN_SMK_MAX_TREE_NODES)
            cap = RVN_SMK_MAX_TREE_NODES;
        struct smk_node16 *nodes = realloc(t->nodes, cap * sizeof *nodes);
        if (!nodes)
            return -1;
        t->nodes = nodes;
        t->cap = cap;
    }
    uint32_t idx = t->count++;
    t->nodes[idx] = (struct smk_node16){left, right, val, esc};
    return (int32_t)idx;
}

static inline int32_t tree16_parse_rec(struct smk_tree16 *t, struct smk_bs *bs,
                                       const struct smk_tree8 *lo,
                                       const struct smk_tree8 *hi,
                                       const uint16_t esc[3], unsigned depth)
{
    if (depth > 512u || bs->err)
        return -1;
    uint32_t b = bs_get_bit(bs);
    if (b == 0) {
        uint8_t l = tree8_decode(lo, bs);
        uint8_t h = tree8_decode(hi, bs);
        if (bs->err)
            return -1;
        uint16_t v = (uint16_t)l | ((uint16_t)h << 8);
        for (int8_t k = 0; k < 3; ++k)
            if (v == esc[k])
                return tree16_push(t, -1, -1, 0, k);
        return tree16_push(t, -1, -1, v, -1);
    }
    int32_t idx = tree16_push(t, 0, 0, 0, -1);
    if (idx < 0)
        return -1;
    int32_t left = tree16_parse_rec(t, bs, lo, hi, esc, depth + 1u);
    if (left < 0)
        return -1;
    int32_t right = tree16_parse_rec(t, bs, lo, hi, esc, depth + 1u);
    if (right < 0)
        return -1;
    t->nodes[idx].left = left;
    t->nodes[idx].right = right;
    return idx;
}

static inline int tree16_parse(struct smk_tree16 *t, struct smk_bs *bs)
{
    struct smk_tree8 lo = {0}, hi = {0};
    tree16_free(t);
    uint32_t tag = bs_get_bit(bs);
    if (!bs->err && tag == 0) {
        if (tree16_push(t, -1, -1, 0, -1) == 0)
            return 0;
    } else if (!bs->err && tree8_parse(&lo, bs) == 0 && tree8_parse(&hi, bs) == 0) {
        uint16_t esc[3];
        for (unsigned k = 0; k < 3; ++k)
            esc[k] = (uint16_t)bs_get_bits(bs, 16);
        if (tree16_parse_rec(t, bs, &lo, &hi, esc, 0u) == 0)
            (void)bs_get_bit(bs);
        else
            goto fail;
        if (!bs->err) {
            tree8_free(&lo);
            tree8_free(&hi);
            return 0;
        }
    }
fail:
    tree8_free(&lo);
    tree8_free(&hi);
    tree16_free(t);
    return -1;
}

static inline uint16_t tree16_decode(struct smk_tree16 *t, struct smk_bs *bs)
{
    int32_t idx = 0;
    for (uint32_t steps = 0; steps <= t->count && !bs->err; ++steps) {
        if (idx < 0 || (uint32_t)idx >= t->count)
            break;
        const struct smk_node16 *n = &t->nodes[idx];
        if (n->left < 0) {
            uint16_t val = (n->esc >= 0 && n->esc < 3) ? t->last[n->esc] : n->val;
            if (val != t->last[0]) {
                t->last[2] = t->last[1];
                t->last[1] = t->last[0];
                t->last[0] = val;
            }
            return val;
        }
        idx = bs_get_bit(bs) ? n->right : n->left;
    }
    bs->err = 1;
    return 0;
}

static inline uint8_t pal_scale6(uint8_t v)
{
    v &= 63u;
    return (uint8_t)((v << 2) | (v >> 4));
}

static enum rvn_smk_err
decode_palette(struct rvn_smk *s, const uint8_t *data, size_t len, size_t *consumed)
{
    if (len < 1u)
        return RVN_SMK_ERR_FORMAT;
    size_t pal_sz = (size_t)data[0] * 4u;
    if (pal_sz == 0u || pal_sz > len)
        return RVN_SMK_ERR_FORMAT;

    uint8_t old[256][3];
    memcpy(old, s->palette, sizeof old);
    size_t idx = 0, pos = 1;
    while (idx < 256u) {
        if (pos >= pal_sz)
            return RVN_SMK_ERR_FORMAT;
        uint8_t b = data[pos++];
        if (b & 0x80u) {
            idx += (b & 0x7Fu) + 1u;
        } else if (b & 0x40u) {
            if (pos >= pal_sz)
                return RVN_SMK_ERR_FORMAT;
            uint32_t cnt = (b & 0x3Fu) + 1u;
            uint8_t src = data[pos++];
            while (cnt-- && idx < 256u)
                memcpy(s->palette[idx++], old[src++], sizeof old[0]);
        } else {
            if (pos + 2u > pal_sz)
                return RVN_SMK_ERR_FORMAT;
            s->palette[idx][0] = pal_scale6(b);
            s->palette[idx][1] = pal_scale6(data[pos++]);
            s->palette[idx][2] = pal_scale6(data[pos++]);
            ++idx;
        }
    }
    *consumed = pal_sz;
    return RVN_SMK_OK;
}

static inline enum rvn_smk_err grow_audio(struct rvn_smk *s, uint32_t t, size_t need)
{
    if (need > RVN_SMK_MAX_FRAME_BYTES || (s->audio_max[t] && need > s->audio_max[t]))
        return RVN_SMK_ERR_LIMIT;
    if (need > s->audio_cap[t]) {
        uint8_t *pcm = realloc(s->audio_pcm[t], need);
        if (!pcm) return RVN_SMK_ERR_OOM;
        s->audio_pcm[t] = pcm;
        s->audio_cap[t] = need;
    }
    return RVN_SMK_OK;
}

static inline int emit_pcm(uint8_t *dst, size_t unpacked, size_t *pos,
                           uint16_t val, uint32_t is_16)
{
    size_t width = is_16 ? 2u : 1u;
    if (*pos + width > unpacked) return -1;
    dst[*pos] = (uint8_t)val;
    if (is_16) dst[*pos + 1u] = (uint8_t)(val >> 8);
    *pos += width;
    return 0;
}

static inline enum rvn_smk_err decode_audio_track(struct rvn_smk *s, uint32_t t,
                                                  const uint8_t *data, size_t len,
                                                  size_t *consumed)
{
    if (len < 4u) return RVN_SMK_ERR_FORMAT;
    uint32_t csz = read_u32_le(data);
    if (csz < 4u || csz > len || csz > RVN_SMK_MAX_FRAME_BYTES)
        return RVN_SMK_ERR_FORMAT;
    *consumed = csz;
    s->audio_len[t] = 0u;
    if (!s->audio[t].present) return RVN_SMK_OK;

    uint32_t compressed = s->audio[t].compressed;
    if (compressed && csz < 8u) return RVN_SMK_ERR_FORMAT;
    uint32_t unpacked = compressed ? read_u32_le(data + 4u) : csz - 4u;
    enum rvn_smk_err rc = grow_audio(s, t, unpacked);
    if (rc != RVN_SMK_OK) return rc;
    uint8_t *pcm = s->audio_pcm[t];
    if (!compressed) {
        if (unpacked) memcpy(pcm, data + 4u, unpacked);
        s->audio_len[t] = unpacked;
        return RVN_SMK_OK;
    }

    struct smk_bs bs;
    bs_init(&bs, data + 8u, csz - 8u);
    if (!bs_get_bit(&bs)) {
        if (bs.err) return RVN_SMK_ERR_FORMAT;
        if (unpacked) memset(pcm, 0, unpacked);
        s->audio_len[t] = unpacked;
        return RVN_SMK_OK;
    }
    uint32_t st = bs_get_bit(&bs), b16 = bs_get_bit(&bs);
    if (bs.err) return RVN_SMK_ERR_FORMAT;
    if (st + 1u != s->audio[t].channels || (b16 ? 16u : 8u) != s->audio[t].bits)
        return RVN_SMK_ERR_FORMAT;
    uint32_t ntrees = (st + 1u) * (b16 + 1u);
    struct smk_tree8 tr[4] = {0};
    uint16_t base[2];
    size_t written = 0;

    rc = RVN_SMK_ERR_FORMAT;
    for (uint32_t i = 0; i < ntrees; ++i)
        if (tree8_parse(&tr[i], &bs) != 0) goto cleanup;
    for (int c = (int)st; c >= 0; --c) {
        uint16_t hi = b16 ? (uint16_t)bs_get_bits(&bs, 8) : 0u;
        uint16_t lo = (uint16_t)bs_get_bits(&bs, 8);
        base[c] = (uint16_t)(lo | (hi << 8));
    }
    for (uint32_t c = 0; c <= st; ++c)
        if (emit_pcm(pcm, unpacked, &written, base[c], b16) < 0) goto cleanup;
    while (!bs.err && written < unpacked) {
        for (uint32_t c = 0; c <= st; ++c) {
            if (b16) {
                uint16_t lo = tree8_decode(&tr[c * 2u], &bs);
                uint16_t hi = tree8_decode(&tr[c * 2u + 1u], &bs);
                base[c] = (uint16_t)(base[c] + (lo | (hi << 8)));
            } else {
                base[c] = (uint8_t)(base[c] + tree8_decode(&tr[c], &bs));
            }
            if (emit_pcm(pcm, unpacked, &written, base[c], b16) < 0) goto cleanup;
        }
    }
    if (!bs.err && written == unpacked) {
        s->audio_len[t] = written;
        rc = RVN_SMK_OK;
    }

cleanup:
    for (uint32_t i = 0; i < 4u; ++i) tree8_free(&tr[i]);
    return rc;
}

static inline uint8_t *block_ptr(struct rvn_smk *s, uint32_t blk)
{
    uint32_t bx = blk % (s->info.width / 4u), by = blk / (s->info.width / 4u);
    return s->pixels + ((size_t)by * 4u * s->info.width) + (size_t)bx * 4u;
}

static enum rvn_smk_err
decode_video(struct rvn_smk *s, const uint8_t *data, size_t len)
{
    static const uint16_t sizetab[64] = {
         1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15, 16,
        17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,
        33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48,
        49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 128, 256, 512, 1024, 2048
    };
    for (uint32_t i = 0; i < 4u; ++i)
        memset(s->trees[i].last, 0, sizeof s->trees[i].last);

    struct smk_bs bs;
    bs_init(&bs, data, len);
    uint32_t total = (s->info.width / 4u) * (s->info.height / 4u);
    uint32_t blk = 0, stride = s->info.width;
    while (blk < total && !bs.err) {
        uint16_t tw = tree16_decode(&s->trees[3], &bs);
        uint32_t kind = tw & 3u, run = sizetab[(tw >> 2) & 63u];
        uint8_t hi = (uint8_t)(tw >> 8);
        if (run > total - blk) return RVN_SMK_ERR_FORMAT;
        if (kind == 2u) {
            blk += run;
            continue;
        }
        for (uint32_t r = 0; r < run; ++r) {
            uint8_t *p = block_ptr(s, blk++);
            if (kind == 3u) {
                for (uint32_t y = 0; y < 4u; ++y) memset(p + y * stride, hi, 4u);
            } else if (kind == 0u) {
                uint16_t clr = tree16_decode(&s->trees[1], &bs);
                uint16_t map = tree16_decode(&s->trees[0], &bs);
                uint8_t c1 = (uint8_t)clr, c0 = (uint8_t)(clr >> 8);
                for (uint32_t y = 0; y < 4u; ++y)
                    for (uint32_t x = 0; x < 4u; ++x) {
                        p[y * stride + x] = (map & 1u) ? c0 : c1;
                        map >>= 1;
                    }
            } else {
                for (uint32_t y = 0; y < 4u; ++y) {
                    uint16_t v23 = tree16_decode(&s->trees[2], &bs);
                    uint16_t v01 = tree16_decode(&s->trees[2], &bs);
                    p[y * stride + 2u] = (uint8_t)v23;
                    p[y * stride + 3u] = (uint8_t)(v23 >> 8);
                    p[y * stride] = (uint8_t)v01;
                    p[y * stride + 1u] = (uint8_t)(v01 >> 8);
                }
            }
        }
    }
    return bs.err ? RVN_SMK_ERR_FORMAT : RVN_SMK_OK;
}

void rvn_smk_close(struct rvn_smk **sp)
{
    if (!sp || !*sp) return;
    struct rvn_smk *s = *sp;
    if (s->fp) fclose(s->fp);
    free(s->mem_buf);
    free(s->frame_sizes);
    free(s->frame_types);
    for (int i = 0; i < 4; ++i) tree16_free(&s->trees[i]);
    free(s->pixels);
    for (int i = 0; i < 7; ++i) free(s->audio_pcm[i]);
    free(s->frame_buf);
    free(s);
    *sp = NULL;
}

enum rvn_smk_err rvn_smk_rewind(struct rvn_smk *s)
{
    if (!s) return RVN_SMK_ERR_ARG;
    if (s->fp && (s->data_offset > (uint64_t)LONG_MAX ||
                  fseek(s->fp, (long)s->data_offset, SEEK_SET) != 0))
        return RVN_SMK_ERR_IO;
    s->frame_idx = 0;
    s->cur_offset = s->data_offset;
    s->broken = 0;
    s->last_err = RVN_SMK_OK;
    memset(s->palette, 0, sizeof s->palette);
    memset(s->pixels, 0, (size_t)s->info.width * s->info.height);
    for (int i = 0; i < 7; ++i) s->audio_len[i] = 0;
    return RVN_SMK_OK;
}

/* The caller has probed the header and validated the version, dimensions and sizes. */
static enum rvn_smk_err
smk_parse_header_and_trees(struct rvn_smk *s, const uint8_t hdr[RVN_SMK_HDR_SIZE],
                           const uint8_t *raw_sizes, const uint8_t *raw_types,
                           const uint8_t *trees_buf)
{
    for (unsigned t = 0; t < 7u; ++t) {
        s->audio_max[t] = read_u32_le(hdr + 0x18u + t * 4u);
        uint32_t aw = read_u32_le(hdr + 0x48u + t * 4u);
        if ((aw & (UINT32_C(1) << 30)) == 0u) continue;
        if ((aw & 0x0F000000u) != 0u) return RVN_SMK_ERR_UNSUPPORTED;
        s->audio[t].present = 1;
        s->audio[t].sample_rate = aw & 0x00FFFFFFu;
        s->audio[t].channels = (aw & (UINT32_C(1) << 28)) ? 2u : 1u;
        s->audio[t].bits = (aw & (UINT32_C(1) << 29)) ? 16u : 8u;
        s->audio[t].compressed = (aw & (UINT32_C(1) << 31)) ? 1u : 0u;
    }

    size_t pixel_count = (size_t)s->info.width * s->info.height;
    s->frame_sizes = calloc(s->total_frames, sizeof *s->frame_sizes);
    s->frame_types = malloc(s->total_frames);
    s->pixels = calloc(pixel_count, sizeof *s->pixels);
    if (!s->frame_sizes || !s->frame_types || !s->pixels) return RVN_SMK_ERR_OOM;
    for (size_t i = 0; i < s->total_frames; ++i)
        s->frame_sizes[i] = read_u32_le(raw_sizes + i * 4u);
    memcpy(s->frame_types, raw_types, s->total_frames);

    struct smk_bs bs;
    bs_init(&bs, trees_buf, s->info.trees_size);
    for (int i = 0; i < 4; ++i)
        if (tree16_parse(&s->trees[i], &bs) != 0 || bs.err)
            return RVN_SMK_ERR_FORMAT;
    s->data_offset = RVN_SMK_HDR_SIZE + (uint64_t)s->total_frames * 5u + s->info.trees_size;
    s->cur_offset = s->data_offset;
    return RVN_SMK_OK;
}

static enum rvn_smk_err smk_validate_hdr(const uint8_t *hdr, struct rvn_smk_info *info,
                                        uint32_t *out_total)
{
    enum rvn_media_err me = rvn_smk_probe(hdr, RVN_SMK_HDR_SIZE, info);
    if (me == RVN_MEDIA_ERR_LIMIT) return RVN_SMK_ERR_LIMIT;
    if (me != RVN_MEDIA_OK) return RVN_SMK_ERR_FORMAT;
    if (info->version != 2 || (info->width & 3u) || (info->height & 3u))
        return RVN_SMK_ERR_UNSUPPORTED;
    if (info->frames > RVN_SMK_MAX_FRAMES - 1u || !info->trees_size ||
        info->trees_size > RVN_SMK_MAX_TREES_BYTES) return RVN_SMK_ERR_LIMIT;
    *out_total = info->frames + ((info->flags & 1u) ? 1u : 0u);
    return RVN_SMK_OK;
}

enum rvn_smk_err rvn_smk_open_mem(const uint8_t *buf, size_t len, struct rvn_smk **out)
{
    if (out) *out = NULL;
    if (!buf || !out) return RVN_SMK_ERR_ARG;
    if (len < RVN_SMK_HDR_SIZE) return RVN_SMK_ERR_FORMAT;
    if (len > RVN_MEDIA_MAX_BYTES) return RVN_SMK_ERR_LIMIT;
    struct rvn_smk_info info;
    uint32_t total;
    enum rvn_smk_err rc = smk_validate_hdr(buf, &info, &total);
    if (rc != RVN_SMK_OK) return rc;
    size_t remaining = len - RVN_SMK_HDR_SIZE;
    if (total > remaining / 5u || info.trees_size > remaining - (size_t)total * 5u)
        return RVN_SMK_ERR_FORMAT;
    struct rvn_smk *s = calloc(1, sizeof *s);
    if (!s) return RVN_SMK_ERR_OOM;
    s->info = info;
    s->total_frames = total;
    s->mem_len = len;
    s->mem_buf = malloc(len);
    rc = RVN_SMK_ERR_OOM;
    if (s->mem_buf) {
        memcpy(s->mem_buf, buf, len);
        const uint8_t *table = s->mem_buf + RVN_SMK_HDR_SIZE;
        rc = smk_parse_header_and_trees(s, s->mem_buf, table,
                                       table + (size_t)total * 4u, table + (size_t)total * 5u);
    }
    if (rc == RVN_SMK_OK) *out = s;
    else rvn_smk_close(&s);
    return rc;
}

enum rvn_smk_err rvn_smk_open_file(const char *path, struct rvn_smk **out)
{
    if (out) *out = NULL;
    if (!path || !*path || !out) return RVN_SMK_ERR_ARG;
    FILE *fp = fopen(path, "rb");
    if (!fp) return RVN_SMK_ERR_IO;
    uint8_t hdr[RVN_SMK_HDR_SIZE];
    struct rvn_smk_info info;
    uint32_t total;
    enum rvn_smk_err rc;
    if (fread(hdr, 1, sizeof hdr, fp) != sizeof hdr) {
        rc = ferror(fp) ? RVN_SMK_ERR_IO : RVN_SMK_ERR_FORMAT;
    } else {
        rc = smk_validate_hdr(hdr, &info, &total);
    }
    if (rc != RVN_SMK_OK) {
        fclose(fp);
        return rc;
    }
    size_t tbl_bytes = (size_t)total * 5u;
    uint8_t *table = malloc(tbl_bytes), *trees = malloc(info.trees_size);
    struct rvn_smk *s = NULL;
    if (!table || !trees) {
        rc = RVN_SMK_ERR_OOM;
    } else if (fread(table, 1, tbl_bytes, fp) != tbl_bytes ||
               fread(trees, 1, info.trees_size, fp) != info.trees_size) {
        rc = ferror(fp) ? RVN_SMK_ERR_IO : RVN_SMK_ERR_FORMAT;
    } else if (!(s = calloc(1, sizeof *s))) {
        rc = RVN_SMK_ERR_OOM;
    } else {
        s->fp = fp;
        fp = NULL;
        s->info = info;
        s->total_frames = total;
        rc = smk_parse_header_and_trees(s, hdr, table, table + (size_t)total * 4u, trees);
    }
    free(trees);
    free(table);
    if (fp) fclose(fp);
    if (rc == RVN_SMK_OK) *out = s;
    else rvn_smk_close(&s);
    return rc;
}

enum rvn_smk_err rvn_smk_next_frame(struct rvn_smk *s)
{
    if (!s) return RVN_SMK_ERR_ARG;
    if (s->frame_idx >= s->info.frames) return RVN_SMK_ERR_EOF;
    if (s->broken) return s->last_err;
    const uint64_t saved_off = s->cur_offset;
    enum rvn_smk_err rc;
    uint32_t sz = s->frame_sizes[s->frame_idx] & ~UINT32_C(3);
    uint8_t typ = s->frame_types[s->frame_idx];
    if (sz > RVN_SMK_MAX_FRAME_BYTES) {
        rc = RVN_SMK_ERR_LIMIT;
        goto fail;
    }
    const uint8_t empty = 0;
    const uint8_t *data = &empty;
    if (s->mem_buf) {
        if (s->cur_offset > s->mem_len || sz > s->mem_len - s->cur_offset) {
            rc = RVN_SMK_ERR_FORMAT;
            goto fail;
        }
        data = s->mem_buf + s->cur_offset;
    } else if (sz) {
        if (sz > s->frame_cap) {
            uint8_t *buf = realloc(s->frame_buf, sz);
            if (!buf) {
                rc = RVN_SMK_ERR_OOM;
                goto fail;
            }
            s->frame_buf = buf;
            s->frame_cap = sz;
        }
        if (fread(s->frame_buf, 1, sz, s->fp) != sz) {
            rc = ferror(s->fp) ? RVN_SMK_ERR_IO : RVN_SMK_ERR_FORMAT;
            goto fail;
        }
        data = s->frame_buf;
    }
    memset(s->audio_len, 0, sizeof s->audio_len);

    size_t off = 0;
    if (typ & 1u) {
        rc = decode_palette(s, data, sz, &off);
        if (rc != RVN_SMK_OK) goto fail;
    }
    for (uint32_t t = 0; t < 7u; ++t) {
        if (!(typ & (1u << (t + 1u)))) continue;
        size_t consumed;
        rc = decode_audio_track(s, t, data + off, sz - off, &consumed);
        if (rc != RVN_SMK_OK) goto fail;
        off += consumed;
    }
    if (off < sz) {
        rc = decode_video(s, data + off, sz - off);
        if (rc != RVN_SMK_OK) goto fail;
    }
    s->cur_offset += sz;
    ++s->frame_idx;
    return RVN_SMK_OK;

fail:
    s->cur_offset = saved_off;
    if (s->fp && saved_off <= (uint64_t)LONG_MAX)
        (void)fseek(s->fp, (long)saved_off, SEEK_SET);
    memset(s->audio_len, 0, sizeof s->audio_len);
    s->broken = 1;
    s->last_err = rc;
    return rc;
}

void rvn_smk_get_info(const struct rvn_smk *s, struct rvn_smk_info *out)
{
    if (s && out) *out = s->info;
}

int rvn_smk_get_audio_info(const struct rvn_smk *s, uint32_t track, struct rvn_smk_audio_info *out)
{
    if (!s || !out || track >= 7u) return 0;
    *out = s->audio[track];
    return out->present != 0;
}

uint32_t rvn_smk_frame_index(const struct rvn_smk *s)
{
    return s ? s->frame_idx : 0u;
}

enum rvn_smk_err rvn_smk_copy_rgba(const struct rvn_smk *s, uint8_t *out_rgba, uint32_t out_w, uint32_t out_h)
{
    if (!s || !out_rgba || !s->pixels) return RVN_SMK_ERR_ARG;
    if (out_w != s->info.width ||
        (out_h != s->info.height && out_h != s->info.height * 2u)) return RVN_SMK_ERR_ARG;
    const uint32_t row_scale = out_h == s->info.height ? 1u : 2u;
    for (uint32_t y = 0; y < out_h; ++y) {
        const uint8_t *row = s->pixels + (size_t)(y / row_scale) * out_w;
        for (uint32_t x = 0; x < out_w; ++x, out_rgba += 4) {
            memcpy(out_rgba, s->palette[row[x]], 3);
            out_rgba[3] = 255u;
        }
    }
    return RVN_SMK_OK;
}

const uint8_t *rvn_smk_audio_bytes(const struct rvn_smk *s, uint32_t track, size_t *out_len)
{
    const size_t len = s && track < 7u ? s->audio_len[track] : 0u;
    if (out_len) *out_len = len;
    return len ? s->audio_pcm[track] : NULL;
}

uint64_t rvn_smk_frame_digest(const struct rvn_smk *s)
{
    if (!s) return 0;
    struct rvn_hash hash;
    rvn_hash_init(&hash);
    rvn_hash_u32(&hash, s->frame_idx);
    rvn_hash_u32(&hash, s->info.width);
    rvn_hash_u32(&hash, s->info.height);
    rvn_hash_bytes(&hash, s->palette, sizeof s->palette);
    if (s->pixels) rvn_hash_bytes(&hash, s->pixels, (size_t)s->info.width * s->info.height);
    for (uint32_t t = 0; t < 7u; ++t) {
        rvn_hash_u64(&hash, s->audio_len[t]);
        if (s->audio_pcm[t] && s->audio_len[t]) {
            rvn_hash_bytes(&hash, s->audio_pcm[t], s->audio_len[t]);
        }
    }
    return rvn_hash_digest(&hash);
}
