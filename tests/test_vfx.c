/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "render/vfx.h"
#include "render/render.h"
#include "core/core.h"
#include "vfs/vfs.h"
#include "sim/spell.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
  if (!(cond)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
    return 1; \
  } \
} while (0)

static int synthetic_null_vfs(void)
{
  struct rvn_vfx_system *sys = rvn_vfx_create(NULL);
  CHECK(sys != NULL);
  CHECK(rvn_vfx_active_count(sys) == 0u);
  struct rvn_vfx_spawn_params vp = {
    .model_path = "Imagery/Magic/fireball.i3d",
    .kind = RVN_VFX_NORMAL
  };
  CHECK(rvn_vfx_spawn(sys, &vp) == -1);
  CHECK(rvn_vfx_move_tag(sys, "missing", 10, 20, 0, 0) == 0);
  rvn_vfx_step(sys, 1.0f);
  CHECK(rvn_vfx_active_count(sys) == 0u);
  char sfx[32];
  CHECK(rvn_vfx_pop_sfx(sys, sfx, sizeof sfx) == 0);
  rvn_vfx_clear(sys);
  rvn_vfx_destroy(sys);
  return 0;
}

static uint64_t digest_emitted_sprites(const struct rvn_world_sprite *sp, uint32_t count)
{
  struct rvn_hash h;
  rvn_hash_init(&h);
  rvn_hash_u32(&h, count);
  for (uint32_t i = 0; i < count; ++i) {
    rvn_hash_u32(&h, (uint32_t)sp[i].x);
    rvn_hash_u32(&h, (uint32_t)sp[i].y);
    rvn_hash_u32(&h, (uint32_t)sp[i].z);
    rvn_hash_u32(&h, sp[i].w);
    rvn_hash_u32(&h, sp[i].h);
    if (sp[i].rgba && sp[i].w > 0u && sp[i].h > 0u)
      rvn_hash_bytes(&h, sp[i].rgba, (size_t)sp[i].w * sp[i].h * 4u);
  }
  return rvn_hash_digest(&h);
}

static int owner_vfx(const char *root)
{
  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
  CHECK(rvn_vfs_mount_zip_under(&vfs, root, "imagery.rvi") == RVN_VFS_OK);

  struct rvn_vfx_system *sys = rvn_vfx_create(&vfs);
  struct rvn_vfx_system *dup = rvn_vfx_create(&vfs);
  CHECK(sys != NULL && dup != NULL);

  struct rvn_world_view view = {.cam_x = 1207, .cam_y = 547, .cam_z = 17};
  struct rvn_world_sprite sprites[32];
  struct rvn_world_light lights[4];
  uint32_t scount = 0u, lcount = 0u;

  /* 1. Spawn gvortex.I3D with tag, green light, partsys particles, and play SFX cue. */
  struct rvn_vfx_spawn_params vortex = {
    .model_path = "Imagery/Magic/gvortex.I3D",
    .tag = "gvortex",
    .kind = RVN_VFX_NORMAL,
    .x = 1207, .y = 547, .z = -3,
    .frame_rate = 4.0f,
    .seed = 0x12345678u,
    .has_light = 1u,
    .light_r = 40u, .light_g = 255u, .light_b = 96u,
    .light_intensity = 180u, .light_radius = 320u, .light_mult = 200u
  };
  CHECK(rvn_vfx_spawn(sys, &vortex) == 0);
  CHECK(rvn_vfx_spawn(dup, &vortex) == 0);
  CHECK(rvn_vfx_active_count(sys) == 1u);
  CHECK(rvn_vfx_move_tag(sys, "gvortex", 0, 0, 20, 1) == 1);
  CHECK(rvn_vfx_move_tag(dup, "gvortex", 0, 0, 20, 1) == 1);

  int sfx_popped = 0;
  for (unsigned t = 0; t < 30u; ++t) {
    rvn_vfx_step(sys, 1.0f);
    rvn_vfx_step(dup, 1.0f);
    char cue[32];
    while (rvn_vfx_pop_sfx(sys, cue, sizeof cue)) {
      if (cue[0]) ++sfx_popped;
    }
  }
  scount = 0u; lcount = 0u;
  rvn_vfx_emit_sprites(sys, &view, 640u, 480u, sprites, &scount, 32u, lights, &lcount, 4u);
  CHECK(scount >= 1u && sprites[0].rgba != NULL && sprites[0].w > 0u && sprites[0].h > 0u);
  CHECK(lcount >= 1u && lcount <= 4u && lights[0].g == 255u);
  CHECK(sfx_popped >= 1);

  /* Determinism: same seed stepped identically emits bit-identical RGBA buffers. */
  struct rvn_world_sprite dup_sprites[32];
  uint32_t dup_scount = 0u, dup_lcount = 0u;
  rvn_vfx_emit_sprites(dup, &view, 640u, 480u, dup_sprites, &dup_scount, 32u, lights, &dup_lcount, 4u);
  CHECK(scount == dup_scount);
  CHECK(digest_emitted_sprites(sprites, scount) == digest_emitted_sprites(dup_sprites, dup_scount));

  rvn_vfx_stop_tag(sys, "gvortex");
  CHECK(rvn_vfx_active_count(sys) == 0u);
  rvn_vfx_clear(dup);

  /* 2. PLAY cues repeat across animation wraps. */
  struct rvn_vfx_spawn_params looping = vortex;
  looping.loop = 1u;
  looping.frame_rate = 13.0f;
  rvn_vfx_clear(sys);
  CHECK(rvn_vfx_spawn(sys, &looping) == 0);
  sfx_popped = 0;
  for (unsigned t = 0; t < 45u; ++t) {
    char cue[32];
    rvn_vfx_step(sys, 1.0f);
    while (rvn_vfx_pop_sfx(sys, cue, sizeof cue)) ++sfx_popped;
  }
  CHECK(sfx_popped >= 2);

  /* 3. Emitter world transforms change the sprite digest and remain deterministic. */
  rvn_vfx_clear(sys);
  struct rvn_vfx_spawn_params transformed = vortex;
  transformed.yaw_rad = 0.0f;
  transformed.scale_mul = 1.0f;
  CHECK(rvn_vfx_spawn(sys, &transformed) == 0);
  for (unsigned t = 0; t < 20u; ++t) rvn_vfx_step(sys, 1.0f);
  scount = 0u;
  rvn_vfx_emit_sprites(sys, &view, 640u, 480u, sprites, &scount, 32u, NULL, NULL, 0u);
  CHECK(scount >= 1u);
  const uint64_t base_digest = digest_emitted_sprites(sprites, scount);

  rvn_vfx_clear(sys);
  transformed.yaw_rad = 1.2f;
  transformed.scale_mul = 1.35f;
  CHECK(rvn_vfx_spawn(sys, &transformed) == 0);
  CHECK(rvn_vfx_spawn(dup, &transformed) == 0);
  for (unsigned t = 0; t < 20u; ++t) {
    rvn_vfx_step(sys, 1.0f);
    rvn_vfx_step(dup, 1.0f);
  }
  scount = 0u; dup_scount = 0u;
  rvn_vfx_emit_sprites(sys, &view, 640u, 480u, sprites, &scount, 32u, NULL, NULL, 0u);
  rvn_vfx_emit_sprites(dup, &view, 640u, 480u, dup_sprites, &dup_scount, 32u, NULL, NULL, 0u);
  CHECK(scount >= 1u && scount == dup_scount);
  const uint64_t transformed_digest = digest_emitted_sprites(sprites, scount);
  CHECK(transformed_digest != base_digest);
  CHECK(transformed_digest == digest_emitted_sprites(dup_sprites, dup_scount));
  rvn_vfx_clear(sys);

  /* 4. Projectile lifecycle: Fireball launch -> fly -> explode -> expires cleanly. */
  struct rvn_vfx_spawn_params fb = {
    .model_path = "Imagery/Magic/fireball.i3d",
    .kind = RVN_VFX_PROJECTILE,
    .x = 1207, .y = 547, .z = 20,
    .target_x = 1280, .target_y = 547, .target_z = 20,
    .frame_rate = 1.0f,
    .speed_per_frame = 14.0f,
    .seed = 42u
  };
  CHECK(rvn_vfx_spawn(sys, &fb) == 0);
  CHECK(rvn_vfx_active_count(sys) == 1u);
  int saw_flight_sprite = 0;
  for (unsigned t = 0; t < 240u && rvn_vfx_active_count(sys) > 0u; ++t) {
    rvn_vfx_step(sys, 1.0f);
    if (rvn_vfx_active_count(sys) > 0u && !saw_flight_sprite) {
      scount = 0u;
      rvn_vfx_emit_sprites(sys, &view, 640u, 480u, sprites, &scount, 32u, NULL, NULL, 0u);
      if (scount >= 1u) saw_flight_sprite = 1;
    }
  }
  CHECK(saw_flight_sprite == 1);
  CHECK(rvn_vfx_active_count(sys) == 0u);

  /* The projectile reaches its target after six ticks; the burst must persist. */
  CHECK(rvn_vfx_spawn(sys, &fb) == 0);
  for (unsigned t = 0; t < 16u; ++t) {
    rvn_vfx_step(sys, 1.0f);
    CHECK(rvn_vfx_active_count(sys) == 1u);
  }
  for (unsigned t = 16u; t < 240u && rvn_vfx_active_count(sys) > 0u; ++t)
    rvn_vfx_step(sys, 1.0f);
  CHECK(rvn_vfx_active_count(sys) == 0u);

  /* 5. Beam lifecycle: Lightning newlightstrip emits sprites and respects max_lights cap. */
  struct rvn_vfx_spawn_params beam = {
    .model_path = "Imagery/Magic/newlightstrip.i3d",
    .kind = RVN_VFX_BEAM,
    .x = 1207, .y = 547, .z = 36,
    .target_x = 1320, .target_y = 580, .target_z = 36,
    .frame_rate = 1.0f,
    .has_light = 1u, .light_r = 120u, .light_g = 190u, .light_b = 255u,
    .light_intensity = 200u, .light_radius = 280u, .light_mult = 200u,
    .seed = 77u
  };
  CHECK(rvn_vfx_spawn(sys, &beam) == 0);
  rvn_vfx_step(sys, 2.0f);
  scount = 0u; lcount = 0u;
  rvn_vfx_emit_sprites(sys, &view, 640u, 480u, sprites, &scount, 32u, lights, &lcount, 0u);
  CHECK(scount >= 1u && lcount == 0u);
  lcount = 0u;
  rvn_vfx_emit_sprites(sys, &view, 640u, 480u, sprites, &scount, 32u, lights, &lcount, 1u);
  CHECK(lcount == 1u);

  /* 6. Comet particles remain visible after the model expires. */
  rvn_vfx_clear(sys);
  struct rvn_vfx_spawn_params comet = {
    .model_path = "Imagery/Magic/comet.I3D",
    .kind = RVN_VFX_NORMAL,
    .x = 1207, .y = 547, .z = 0,
    .max_ticks = 20u,
    .frame_rate = 1.0f,
    .seed = 99u
  };
  CHECK(rvn_vfx_spawn(sys, &comet) == 0);
  for (unsigned t = 0; t < 20u; ++t) rvn_vfx_step(sys, 1.0f);
  CHECK(rvn_vfx_active_count(sys) == 1u);
  scount = 0u;
  rvn_vfx_emit_sprites(sys, &view, 640u, 480u, sprites, &scount, 32u, NULL, NULL, 0u);
  CHECK(scount >= 1u);
  for (unsigned t = 0; t < 700u && rvn_vfx_active_count(sys) > 0u; ++t)
    rvn_vfx_step(sys, 1.0f);
  CHECK(rvn_vfx_active_count(sys) == 0u);

  static const char *const models[] = {
    "fireball.i3d", "icebolt.i3d", "newlightstrip.i3d", "funnel.i3d",
    "firewind.i3d", "firecone.i3d", "manadrain.i3d", "paralize.i3d",
    "rocks.i3d", "tornado.i3d", "shriek.i3d", "yenergy.I3D", "heal.i3d",
    "cataclysm.i3d", "fireflash.i3d", "poisoncloud.I3D", "maelstrom.I3D",
    "teleportation.I3D", "jattack.I3D", "comet.I3D", "yabsorb.I3D",
    "yenergylose.I3D", "vapor.i3d"
  };
  for (size_t i = 0; i < sizeof models / sizeof models[0]; ++i) {
    struct rvn_vfx_spawn_params sweep = {
      .kind = RVN_VFX_NORMAL, .x = 1207, .y = 547, .z = 17,
      .frame_rate = 1.0f, .scale_mul = 1.0f
    };
    snprintf(sweep.model_path, sizeof sweep.model_path, "Imagery/Magic/%s", models[i]);
    rvn_vfx_clear(sys);
    CHECK(rvn_vfx_spawn(sys, &sweep) == 0);
    int visible = 0;
    for (unsigned t = 0; t < 30u; ++t) {
      rvn_vfx_step(sys, 1.0f);
      scount = 0u;
      rvn_vfx_emit_sprites(sys, &view, 640u, 480u, sprites, &scount, 32u, NULL, NULL, 0u);
      for (uint32_t j = 0; j < scount; ++j)
        if (sprites[j].w > 0u && sprites[j].h > 0u) visible = 1;
    }
    CHECK(visible);
  }

  struct rvn_vfs resources;
  rvn_vfs_init(&resources);
  if (rvn_vfs_mount_zip_under(&resources, root, "resources.rvr") == RVN_VFS_OK) {
    struct rvn_spell_catalog catalog = {0};
    CHECK(rvn_spell_catalog_load_vfs(&resources, "spell.def", &catalog) == 0);
    for (uint32_t i = 0; i < catalog.variant_count; ++i) {
      const struct rvn_spell_variant *var = &catalog.variants[i];
      CHECK(var->spell_idx >= 0 && (uint32_t)var->spell_idx < catalog.spell_count);
      enum rvn_spell_vfx_mode mode;
      struct rvn_vfx_spawn_params sweep = {
        .x = 1207, .y = 547, .z = 17, .target_x = 1280, .target_y = 547,
        .target_z = 17, .frame_rate = 1.0f, .scale_mul = 1.0f
      };
      CHECK(rvn_spell_resolve_vfx(&catalog.spells[var->spell_idx], var, NULL,
                                  sweep.model_path, sizeof sweep.model_path, &mode) == 0);
      sweep.kind = mode == RVN_SPELL_VFX_PROJECTILE ? RVN_VFX_PROJECTILE :
                   mode == RVN_SPELL_VFX_BEAM ? RVN_VFX_BEAM : RVN_VFX_NORMAL;
      rvn_vfx_clear(sys);
      CHECK(rvn_vfx_spawn(sys, &sweep) == 0);
      int visible = 0;
      for (unsigned t = 0; t < 6u; ++t) {
        rvn_vfx_step(sys, 1.0f);
        scount = 0u;
        rvn_vfx_emit_sprites(sys, &view, 640u, 480u, sprites, &scount, 32u, NULL, NULL, 0u);
        for (uint32_t j = 0; j < scount; ++j)
          if (sprites[j].w > 0u && sprites[j].h > 0u) visible = 1;
      }
      CHECK(visible);
    }
    rvn_spell_catalog_free(&catalog);
  }
  rvn_vfs_destroy(&resources);

  rvn_vfx_destroy(dup);
  rvn_vfx_destroy(sys);
  rvn_vfs_destroy(&vfs);
  return 0;
}

int main(void)
{
  if (synthetic_null_vfs())
    return 1;
  const char *owner = getenv("RVN_OWNER_DIR");
  if (owner && *owner && owner_vfx(owner))
    return 1;
  return 0;
}
