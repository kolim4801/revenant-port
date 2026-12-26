/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_FMT_CGSR_H
#define RVN_FMT_CGSR_H

#include <stddef.h>
#include <stdint.h>

#define RVN_CGSR_MAX_BYTES (16u * 1024u * 1024u)
#define RVN_CGSR_MAX_OFFSETS 4096u
#define RVN_CGSR_MAX_STATES 512u
#define RVN_CGSR_MAX_DIM 4096u
#define RVN_HDRS_MAX_ENTRIES 16384u
#define RVN_TN_BYTES 768u
#define RVN_TN_PIXELS 384u

enum rvn_cgsr_err {
    RVN_CGSR_OK = 0,
    RVN_CGSR_ERR_ARG,
    RVN_CGSR_ERR_FORMAT,
    RVN_CGSR_ERR_UNSUPPORTED,
    RVN_CGSR_ERR_LIMIT,
    RVN_CGSR_ERR_OOM
};

enum rvn_cgsr_kind {
    RVN_CGSR_KIND_UNKNOWN = 0,
    RVN_CGSR_KIND_BITMAPS,
    RVN_CGSR_KIND_MODEL3D,
    RVN_CGSR_KIND_EFFECT3D
};

enum rvn_cgsr_bm_flags {
    RVN_BM_8BIT = 0x0001u,
    RVN_BM_15BIT = 0x0002u,
    RVN_BM_16BIT = 0x0004u,
    RVN_BM_ZBUF = 0x0020u,
    RVN_BM_NORMAL = 0x0040u,
    RVN_BM_ALIAS = 0x0080u,
    RVN_BM_ALPHA = 0x0100u,
    RVN_BM_REG_CENTER = 0x0400u,
    RVN_BM_COMPRESSED = 0x4000u,
    RVN_BM_CHUNKED = 0x8000u,
    RVN_BM_ARGB4444 = 0x10000u
};

enum rvn_cgsr_walkmap_state {
    RVN_CGSR_WALKMAP_NONE = 0,
    RVN_CGSR_WALKMAP_VALID = 1,
    RVN_CGSR_WALKMAP_INVALID = 2
};

enum rvn_cgsr_slice_state {
    RVN_CGSR_SLICES_NONE = 0,
    RVN_CGSR_SLICES_VALID = 1,
    RVN_CGSR_SLICES_INVALID = 2
};

struct rvn_cgsr_state {
    char name[33];
    uint32_t anim_flags, frames;
    uint16_t width, height;
    int16_t regx, regy;
    int16_t regz;
    int16_t walk_regx, walk_regy, walk_regz;
    uint16_t walk_w, walk_h;
    uint32_t walk_off;
    uint16_t anim_flags16, anim_frames;
    int16_t anim_regx, anim_regy; /* Signed animation top-left offsets from the anchor. */
    int16_t anim_regz;
    uint16_t inv_bm_start, inv_bm_count;
    uint16_t anim_bm_start, anim_bm_count;
    uint16_t world_bm_index; /* UINT16_MAX for animation-only or unresolved states. */
    uint8_t loop_closed;
};

struct rvn_cgsr_bitmap {
    uint32_t width, height, raw_width, raw_height;
    int32_t regx, regy;
    uint32_t flags, drawmode, keycolor, offset;
    uint32_t data_off, data_size, pal_off, pal_size, alpha_off, alpha_size;
    uint32_t zbuf_off, zbuf_size, norm_off, norm_size, alias_off, alias_size;
    uint8_t dim_corrupt;
};

struct rvn_cgsr_i3d_table {
    uint32_t off, count;
};

struct rvn_cgsr_i3d_trs {
    float t[3], r[3], s[3];
    int64_t parent;
};

enum rvn_cgsr_i3d_light_mode {
    RVN_I3D_LIGHT_DEFAULT = 0,
    RVN_I3D_LIGHT_UNLIT_ALBEDO = 1,
    RVN_I3D_LIGHT_PAPERDOLL = 2
};

struct rvn_cgsr_i3d_tex_bank {
    uint32_t count;
    uint32_t *w, *h;
    uint8_t **rgba;
    uint8_t *has_alpha;
};

enum rvn_i3d_blend_mode {
    RVN_I3D_BLEND_OPAQUE = 0,
    RVN_I3D_BLEND_ALPHA,
    RVN_I3D_BLEND_LITALPHA,
    RVN_I3D_BLEND_ADD,
    RVN_I3D_BLEND_LITADD,
    RVN_I3D_BLEND_NOCHECKZ,
    RVN_I3D_BLEND_LITALPHAZ,
    RVN_I3D_BLEND_LITADDZ,
    RVN_I3D_BLEND_ALPHAADD
};

enum rvn_i3d_obj_flags {
    RVN_I3D_OBJ_BILLBOARD = 1u,
    RVN_I3D_OBJ_HIDDEN = 2u,
    RVN_I3D_OBJ_NOCHECKZ = 4u
};

struct rvn_cgsr_i3d_script_event {
    uint32_t state, frame;
    char cmd[24];
    char arg[512];
};

struct rvn_i3d_fx_opts {
    enum rvn_i3d_blend_mode blend;
    uint64_t hidden_obj_mask;
    const float *obj_scroll_uv;
    const float *obj_fade_rgba;
    int billboard_camera;
    /* Per-object [u0, v0, du, dv]. NULL or nonpositive extents use identity. */
    const float *obj_uv_rect;
};

struct rvn_cgsr_i3d_info {
    uint32_t vertex_count, face_count, material_count, texture_count, bone_count;
    int32_t min_x_q16, min_y_q16, min_z_q16;
    int32_t max_x_q16, max_y_q16, max_z_q16;
    uint8_t base_rgb[3];
    uint8_t _pad;
};

struct rvn_cgsr {
    enum rvn_cgsr_kind kind;
    uint16_t n_offsets, hdr_flags;
    uint32_t data_size, uncomp_size, hdr_size, data_base, payload_len, tail_slack;
    uint32_t hdr_version, state_count, walkmap_off, walkmap_len;
    uint32_t walkmap_packed_len;
    enum rvn_cgsr_walkmap_state walkmap_state;
    enum rvn_cgsr_slice_state slice_state;
    struct rvn_cgsr_state *states;
    struct rvn_cgsr_bitmap *bitmaps;
    uint32_t i3d_flags, i3d_version;
    uint8_t i3d_legacy_valid;
    struct rvn_cgsr_i3d_table i3d_tables[5];
    uint8_t *raw;
    size_t raw_len;
};

struct rvn_tn {
    uint8_t is_empty;
    uint32_t w, h;
    uint16_t raw555[RVN_TN_PIXELS];
    uint8_t rgba[RVN_TN_PIXELS * 4u];
};

struct rvn_hdrs_entry {
    char path[80];
    uint32_t hdr_size, hdr_off, thumb_size, thumb_off;
};

struct rvn_hdrs {
    uint32_t version, count;
    struct rvn_hdrs_entry *entries;
    uint8_t *raw;
    size_t raw_len;
};

const char *rvn_cgsr_strerror(enum rvn_cgsr_err err);
void rvn_cgsr_init(struct rvn_cgsr *c);
void rvn_cgsr_free(struct rvn_cgsr *c);
/* Initialize out before first use. Success replaces its owned data.
 * Invalid state partitions set slice_state to RVN_CGSR_SLICES_INVALID and
 * allow container parsing to succeed. Raw index decoding and walkmap access
 * remain available. */
enum rvn_cgsr_err rvn_cgsr_parse(const uint8_t *buf, size_t len, struct rvn_cgsr *out);
/* Return the name after a valid decimal weight prefix. */
const char *rvn_cgsr_state_base_name(const char *state_name, uint32_t *out_weight);
/* Match a base name case-insensitively, preferring the highest weight. */
int rvn_cgsr_find_state(const struct rvn_cgsr *c, const char *base_name,
                        uint32_t *out_state_index);
/* Select a state bitmap and its optional registration outputs.
 * Return RVN_CGSR_ERR_FORMAT if parsing recorded RVN_CGSR_SLICES_INVALID. */
enum rvn_cgsr_err rvn_cgsr_i2d_resolve(const struct rvn_cgsr *c, uint32_t state_index,
                                      uint32_t frame_index, int prefer_anim,
                                      uint32_t *out_bm_index, int32_t *out_regx,
                                      int32_t *out_regy);
enum rvn_cgsr_err rvn_cgsr_i2d_resolve_z(const struct rvn_cgsr *c, uint32_t state_index,
    uint32_t frame_index, int prefer_anim, uint32_t *out_bm_index,
    int32_t *out_regx, int32_t *out_regy, int32_t *out_regz);
enum rvn_cgsr_err rvn_cgsr_i3d_inspect(const struct rvn_cgsr *c, struct rvn_cgsr_i3d_info *out);
uint32_t rvn_cgsr_i3d_state_frame_count(const struct rvn_cgsr *c, uint32_t state_index);
int rvn_cgsr_i3d_state_closes_loop(const struct rvn_cgsr *c, uint32_t state_index);
/* Texture banks must initially be zeroed; successful decode replaces ownership. */
void rvn_cgsr_i3d_tex_bank_free(struct rvn_cgsr_i3d_tex_bank *tb);
enum rvn_cgsr_err rvn_cgsr_i3d_tex_bank_decode(const struct rvn_cgsr *c,
    struct rvn_cgsr_i3d_tex_bank *out);
/* I3D objects and eval_trs bone slots correspond 1:1 at indices 0..oc-1.
 * Find the first case-insensitive object-name match across all objects. */
int rvn_cgsr_i3d_find_object(const struct rvn_cgsr *c, const char *name_ci,
                             uint32_t *out_idx);
enum rvn_cgsr_err rvn_cgsr_i3d_eval_trs(const struct rvn_cgsr *c,
    uint32_t state_index, float frame, int loop,
    struct rvn_cgsr_i3d_trs *out_bones, uint32_t bone_cap, uint32_t *out_count);
void rvn_cgsr_i3d_blend_trs(const struct rvn_cgsr_i3d_trs *a,
    const struct rvn_cgsr_i3d_trs *b, uint32_t count, float alpha,
    struct rvn_cgsr_i3d_trs *out);
/* Write a row-major affine transform from the bone's local space to model space. */
int rvn_cgsr_i3d_bone_matrix(const struct rvn_cgsr_i3d_trs *bones,
    uint32_t bone_count, uint32_t bone_idx, float out_mat[16]);
/* Case-insensitive object-name matches in the first 64 objects; invalid data returns 0. */
uint64_t rvn_cgsr_i3d_object_mask(const struct rvn_cgsr *c, const char *name_ci);
uint32_t rvn_cgsr_i3d_script_count(const struct rvn_cgsr *c);
int rvn_cgsr_i3d_script_get(const struct rvn_cgsr *c, uint32_t idx,
                            struct rvn_cgsr_i3d_script_event *out);
uint32_t rvn_cgsr_i3d_object_count(const struct rvn_cgsr *c);
int rvn_cgsr_i3d_object_name(const struct rvn_cgsr *c, uint32_t idx, char *buf, size_t cap);
uint32_t rvn_cgsr_i3d_object_flags(const struct rvn_cgsr *c, uint32_t idx);
enum rvn_i3d_blend_mode rvn_cgsr_i3d_default_blend(const struct rvn_cgsr *c,
    const struct rvn_cgsr_i3d_tex_bank *tex_opt, uint32_t state_index);
enum rvn_cgsr_err rvn_cgsr_i3d_measure_trs(const struct rvn_cgsr *c,
    const struct rvn_cgsr_i3d_trs *bones, uint32_t bone_count,
    float yaw_rad, float scale_mul, uint64_t hidden_obj_mask, int billboard_camera,
    int32_t *out_min_x, int32_t *out_min_y, int32_t *out_max_x, int32_t *out_max_y);
enum rvn_cgsr_err rvn_cgsr_i3d_raster_trs_fx(const struct rvn_cgsr *c,
    const struct rvn_cgsr_i3d_trs *bones, uint32_t bone_count,
    float yaw_rad, float scale_mul, int clamp_to_bounds,
    const struct rvn_i3d_fx_opts *fx_opt, const struct rvn_cgsr_i3d_tex_bank *tex_opt,
    uint8_t *dst_rgba, float *out_depth_px, float *scratch_depth,
    int32_t w, int32_t h, int32_t regx, int32_t regy);
enum rvn_cgsr_err rvn_cgsr_i3d_raster_trs_gbuf(const struct rvn_cgsr *c,
    const struct rvn_cgsr_i3d_trs *bones, uint32_t bone_count,
    float yaw_rad, float scale_mul, int clamp_to_bounds, uint64_t hidden_obj_mask,
    const struct rvn_cgsr_i3d_tex_bank *tex_opt, int light_mode,
    uint8_t *dst_rgba, float *out_depth_px, int8_t *out_normals,
    float *scratch_depth, int32_t w, int32_t h, int32_t regx, int32_t regy);
/* Draw into the existing target using the parent raster's depth and projection. */
enum rvn_cgsr_err rvn_cgsr_i3d_raster_trs_attach(const struct rvn_cgsr *c,
    const struct rvn_cgsr_i3d_trs *bones, uint32_t bone_count,
    const float attach_mat[16], float yaw_rad, float scale_mul,
    const struct rvn_cgsr_i3d_tex_bank *tex_opt, int light_mode,
    uint8_t *dst_rgba, float *out_depth_px, int8_t *out_normals,
    float *shared_depth, int32_t w, int32_t h, int32_t regx, int32_t regy);
enum rvn_cgsr_err rvn_cgsr_i3d_raster_trs_masked(const struct rvn_cgsr *c,
    const struct rvn_cgsr_i3d_trs *bones, uint32_t bone_count,
    float yaw_rad, float scale_mul, int clamp_to_bounds, uint64_t hidden_obj_mask,
    const struct rvn_cgsr_i3d_tex_bank *tex_opt,
    uint8_t *dst_rgba, float *scratch_depth, int32_t w, int32_t h,
    int32_t regx, int32_t regy);
enum rvn_cgsr_err rvn_cgsr_i3d_raster_trs(const struct rvn_cgsr *c,
    const struct rvn_cgsr_i3d_trs *bones, uint32_t bone_count,
    float yaw_rad, float scale_mul, int clamp_to_bounds,
    const struct rvn_cgsr_i3d_tex_bank *tex_opt,
    uint8_t *dst_rgba, float *scratch_depth, int32_t w, int32_t h,
    int32_t regx, int32_t regy);
enum rvn_cgsr_err rvn_cgsr_i3d_metrics(const struct rvn_cgsr *c, uint32_t state_index,
                                      uint32_t *out_w, uint32_t *out_h,
                                      int32_t *out_regx, int32_t *out_regy);
/* Rasterize a rest-pose preview into width * height * 4 caller-owned bytes. */
enum rvn_cgsr_err rvn_cgsr_i3d_decode_rgba_into(const struct rvn_cgsr *c, uint32_t state_index,
                                               uint32_t frame_index, uint8_t *dst_rgba,
                                               size_t dst_bytes);
/* Facing runs clockwise from N (0) through NW (7). S (4) is the default. */
enum rvn_cgsr_err rvn_cgsr_i3d_decode_rgba_facing_into(
  const struct rvn_cgsr *c, uint32_t state_index, uint32_t frame_index,
  uint8_t facing, uint8_t *dst_rgba, size_t dst_bytes);
/* On success, the caller owns *out_rgba. Registration outputs are optional. */
enum rvn_cgsr_err rvn_cgsr_i3d_decode_rgba(const struct rvn_cgsr *c, uint32_t state_index,
                                          uint32_t frame_index, uint8_t **out_rgba,
                                          uint32_t *out_w, uint32_t *out_h,
                                          int32_t *out_regx, int32_t *out_regy);
enum rvn_cgsr_err rvn_cgsr_decode_rgba(const struct rvn_cgsr *c, uint32_t index,
                                     uint8_t **out_rgba, uint32_t *out_w, uint32_t *out_h);
enum rvn_cgsr_err rvn_cgsr_decode_zbuf_into(const struct rvn_cgsr *c, uint32_t index,
    uint16_t *dst_zbuf, size_t dst_pixels);
enum rvn_cgsr_err rvn_cgsr_decode_zbuf(const struct rvn_cgsr *c, uint32_t index,
    uint16_t **out_zbuf, uint32_t *out_w, uint32_t *out_h);
/* Validate that bitmap `index` can decode via rvn_cgsr_decode_rgba() without
 * allocating pixel buffers. Returns RVN_CGSR_OK, RVN_CGSR_ERR_ARG,
 * RVN_CGSR_ERR_FORMAT, or RVN_CGSR_ERR_UNSUPPORTED. */
enum rvn_cgsr_err rvn_cgsr_validate_rgba(const struct rvn_cgsr *c, uint32_t index);
/* Decode bitmap `index` into caller-provided `dst_rgba` (must be at least
 * width * height * 4 bytes) without performing any heap allocations. */
enum rvn_cgsr_err rvn_cgsr_decode_rgba_into(const struct rvn_cgsr *c, uint32_t index,
                                          uint8_t *dst_rgba, size_t dst_bytes);
/* Return parsed walkmap cells for state_index from an rvn_cgsr_parse() result. Returns RVN_CGSR_OK with NULL/0/0 when no walkmap is present, or RVN_CGSR_ERR_FORMAT when the header walkmap block violates the 4-byte padded size invariant (image/model decoding still succeeds). */
enum rvn_cgsr_err rvn_cgsr_walkmap(const struct rvn_cgsr *c, uint32_t state_index,
                                  const uint8_t **out_cells, uint16_t *out_w, uint16_t *out_h);
/* Stable legacy digest over headers, states, bitmaps, and raw bytes.
 * Preserves pre-walkmap baselines. */
uint64_t rvn_cgsr_hash(const struct rvn_cgsr *c);
/* Full deterministic digest including decoded walkmap state, packed length,
 * per-state walkmap registration, dimensions, and offsets, and walkmap cell bytes. */
uint64_t rvn_cgsr_full_hash(const struct rvn_cgsr *c);
enum rvn_cgsr_err rvn_tn_parse(const uint8_t *buf, size_t len, struct rvn_tn *out);
void rvn_hdrs_init(struct rvn_hdrs *h);
void rvn_hdrs_free(struct rvn_hdrs *h);
/* Initialize out before first use. Success replaces its owned data. */
enum rvn_cgsr_err rvn_hdrs_parse(const uint8_t *buf, size_t len, struct rvn_hdrs *out);

#endif /* RVN_FMT_CGSR_H */
