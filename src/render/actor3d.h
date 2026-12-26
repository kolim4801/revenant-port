/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_RENDER_ACTOR3D_H
#define RVN_RENDER_ACTOR3D_H

#include "fmt/cgsr.h"
#include "render/render.h"

struct rvn_vfs;
struct rvn_actor3d_cache;

/* Zero-initialize before first use. The slot owns rgba and shadow_rgba. */
struct rvn_actor3d_slot {
    uint8_t *rgba;
    float *depth;
    int8_t *normals;
    uint32_t w, h;
    int32_t regx, regy;
    uint8_t *shadow_rgba;
    uint32_t shadow_w, shadow_h;
    int32_t shadow_regx, shadow_regy;
    uint32_t cur_state, prev_state;
    float anim_frame, prev_frame, blend_alpha;
    float cur_yaw, target_yaw, yaw_vel;
    int hide_weapon;
    int cur_loop, prev_loop, inited;
    char model_path[256];
    char last_req[32];
    uint32_t snap_cur_state, snap_prev_state;
    float snap_anim_frame, snap_prev_frame, snap_blend_alpha, snap_cur_yaw;
    int snap_cur_loop, snap_prev_loop;
    uint32_t pose_cur_state, pose_prev_state;
    float pose_anim_frame, pose_prev_frame, pose_blend_alpha, pose_yaw;
    int pose_hide_weapon, pose_valid;
    uint32_t pose_w, pose_h, pose_y0, pose_y1;
    char pose_model_path[256];
    char equip_weapon_path[128];
    uint8_t armor_tint_r, armor_tint_g, armor_tint_b, has_armor_tint;
    char pose_equip_weapon_path[128];
    uint8_t pose_armor_tint[4];
};

/* Cache and its reusable scratch buffers are for sequential use. VFS is borrowed. */
struct rvn_actor3d_cache *rvn_actor3d_cache_create(const struct rvn_vfs *vfs);
void rvn_actor3d_cache_destroy(struct rvn_actor3d_cache *cache);
void rvn_actor3d_cache_set_vfs(struct rvn_actor3d_cache *cache, const struct rvn_vfs *vfs);
void rvn_actor3d_slot_free(struct rvn_actor3d_slot *slot);
int rvn_actor3d_has_model(struct rvn_actor3d_cache *cache, const char *imagery_path);
int rvn_actor3d_prewarm(struct rvn_actor3d_cache *cache, const char *model_path);
uint32_t rvn_actor3d_resolve_state(const struct rvn_cgsr *c, const char *req_state,
                                 int *out_loop);
/* dt_frames is elapsed time in 1/30 second units. */
void rvn_actor3d_slot_step_yaw(struct rvn_actor3d_cache *cache,
    struct rvn_actor3d_slot *slot, const char *model_path, const char *req_state,
    float target_yaw_rad, float dt_frames);
void rvn_actor3d_slot_step(struct rvn_actor3d_cache *cache,
    struct rvn_actor3d_slot *slot, const char *model_path, const char *req_state,
    uint8_t target_facing, float dt_frames);
int rvn_actor3d_slot_render(struct rvn_actor3d_cache *cache,
    struct rvn_actor3d_slot *slot, const char *model_path,
    int32_t world_x, int32_t world_y, int32_t world_z,
    uint8_t class_id, uint8_t flags, struct rvn_world_sprite *out_sprite);
int rvn_actor3d_slot_render_at(struct rvn_actor3d_cache *cache,
    struct rvn_actor3d_slot *slot, const char *model_path,
    int32_t world_x, int32_t world_y, int32_t world_z,
    uint8_t class_id, uint8_t flags, float alpha, struct rvn_world_sprite *out_sprite);
void rvn_actor3d_shadow_sprite(const struct rvn_actor3d_cache *cache,
    int32_t world_x, int32_t world_y, int32_t world_z,
    struct rvn_world_sprite *out_shadow);
void rvn_actor3d_slot_shadow_sprite(const struct rvn_actor3d_cache *cache,
    const struct rvn_actor3d_slot *slot,
    int32_t world_x, int32_t world_y, int32_t world_z,
    struct rvn_world_sprite *out_shadow);
int rvn_actor3d_render_rgba_ex(struct rvn_actor3d_cache *cache,
    const char *model_path, const char *req_state, float anim_frame,
    float yaw_rad, float scale_mul, int show_weapon, int warm_paperdoll,
    uint8_t *dst_rgba, int32_t w, int32_t h, int32_t regx, int32_t regy);
int rvn_actor3d_render_rgba_gear(struct rvn_actor3d_cache *cache,
    const char *model_path, const char *req_state, float anim_frame,
    float yaw_rad, float scale_mul, int show_weapon, int warm_paperdoll,
    const char *equip_weapon_path, uint8_t has_armor_tint,
    uint8_t tint_r, uint8_t tint_g, uint8_t tint_b,
    uint8_t *dst_rgba, int32_t w, int32_t h, int32_t regx, int32_t regy);
int rvn_actor3d_render_rgba(struct rvn_actor3d_cache *cache,
    const char *model_path, const char *req_state, float anim_frame,
    float yaw_rad, float scale_mul, uint8_t *dst_rgba,
    int32_t w, int32_t h, int32_t regx, int32_t regy);

#endif
