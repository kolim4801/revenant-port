/* SPDX-License-Identifier: GPL-3.0-or-later */
/* render/vfx: Visual effects particle and model-effect system. */
#ifndef RVN_RENDER_VFX_H
#define RVN_RENDER_VFX_H

#include "render/render.h"

struct rvn_vfs;
struct rvn_vfx_system;

enum rvn_vfx_kind {
  RVN_VFX_NORMAL = 0,
  RVN_VFX_PROJECTILE,
  RVN_VFX_BEAM
};

struct rvn_vfx_spawn_params {
  char model_path[128];
  char state_name[32];
  char tag[32];
  enum rvn_vfx_kind kind;
  int32_t x, y, z;
  int32_t target_x, target_y, target_z;
  float yaw_rad, scale_mul, frame_rate, speed_per_frame;
  uint32_t max_ticks;
  uint32_t seed;
  uint8_t loop, has_light, force_no_ztest;
  uint8_t light_r, light_g, light_b, light_intensity;
  uint16_t light_radius, light_mult;
};

/* Create and return a new VFX system referencing optional VFS. */
struct rvn_vfx_system *rvn_vfx_create(const struct rvn_vfs *vfs);

/* Destroy VFX system and free associated resources. */
void rvn_vfx_destroy(struct rvn_vfx_system *sys);

/* Update VFS reference for VFX system asset loading. */
void rvn_vfx_set_vfs(struct rvn_vfx_system *sys, const struct rvn_vfs *vfs);

/* Stop and clear all active VFX instances. */
void rvn_vfx_clear(struct rvn_vfx_system *sys);

/* Return non-zero if model is cached or available in VFS. */
int rvn_vfx_has_model(struct rvn_vfx_system *sys, const char *path);

/* Preload and cache a VFX model and its textures without spawning an instance. */
int rvn_vfx_prewarm(struct rvn_vfx_system *sys, const char *path);

/* Spawn a new VFX instance using spawn parameters. Returns 0 on success, -1 on error. */
int rvn_vfx_spawn(struct rvn_vfx_system *sys, const struct rvn_vfx_spawn_params *params);

/* Move active VFX instance(s) matching tag. Returns count moved or -1 on error. */
int rvn_vfx_move_tag(struct rvn_vfx_system *sys, const char *tag, int32_t x, int32_t y, int32_t z, int relative);

/* Stop active VFX instance(s) matching tag. */
void rvn_vfx_stop_tag(struct rvn_vfx_system *sys, const char *tag);

/* Return number of currently active VFX instances. */
uint32_t rvn_vfx_active_count(const struct rvn_vfx_system *sys);

/* Step VFX simulation forward by dt_frames ticks. */
void rvn_vfx_step(struct rvn_vfx_system *sys, float dt_frames);

/* Pop next pending audio SFX cue triggered by VFX. Returns 1 if popped, 0 if queue empty. */
int rvn_vfx_pop_sfx(struct rvn_vfx_system *sys, char *out_name, size_t cap);

/* Emit active VFX sprites and dynamic lights into world render view buffers. */
void rvn_vfx_emit_sprites(struct rvn_vfx_system *sys, const struct rvn_world_view *view, uint32_t vw, uint32_t vh, struct rvn_world_sprite *sprites, uint32_t *sprite_count, uint32_t max_sprites, struct rvn_world_light *lights, uint32_t *light_count, uint32_t max_lights);

#endif /* RVN_RENDER_VFX_H */
