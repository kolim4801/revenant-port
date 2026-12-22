/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SCRIPT_LIVE_INC_H
#define RVN_SCRIPT_LIVE_INC_H

static int32_t script_clamp_i32(int64_t v)
{
  if (v < INT32_MIN) return INT32_MIN;
  if (v > INT32_MAX) return INT32_MAX;
  return (int32_t)v;
}

static void push_actor3d_slot(struct rvn_actor3d_slot *slot, const char *model_path,
                              int32_t x, int32_t y, int32_t z, uint8_t class_id,
                              int alive, uint32_t *sprite_count);

static int script_path_stem_ieq(const char *path, const char *name)
{
  if (!path || !*path || !name || !*name)
    return 0;
  const char *base = path;
  for (const char *p = path; *p; ++p) {
    if (*p == '/' || *p == '\\')
      base = p + 1;
  }
  const char *hash = strchr(base, '#');
  size_t blen = hash ? (size_t)(hash - base) : strlen(base);
  if (blen >= 4 && base[blen - 4] == '.') {
    const char *ext = base + blen - 3;
    if ((ext[0] == 'i' || ext[0] == 'I') &&
        (ext[1] == '2' || ext[1] == '3') &&
        (ext[2] == 'd' || ext[2] == 'D'))
      blen -= 4;
  }
  size_t nlen = strlen(name);
  if (blen != nlen)
    return 0;
  for (size_t i = 0; i < blen; ++i) {
    unsigned char ca = (unsigned char)base[i];
    unsigned char cb = (unsigned char)name[i];
    if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
    if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
    if (ca != cb)
      return 0;
  }
  return 1;
}

static int32_t find_script_actor(const char *name)
{
  if (!name || !*name || ascii_ieq(name, "Player") || ascii_ieq(name, "Locke"))
    return 0;
  if (g_render.world_ptr && g_render.combatants) {
    for (uint32_t i = 1; i < g_render.combatant_count; ++i) {
      const uint32_t we = g_render.combatants[i].world_entity;
      if (we < g_render.world_ptr->entity_count &&
          ascii_ieq(g_render.world_ptr->entities[we].name, name))
        return (int32_t)i;
    }
    for (uint32_t i = 1; i < g_render.combatant_count; ++i) {
      const uint32_t we = g_render.combatants[i].world_entity;
      if (we < g_render.world_ptr->entity_count && g_render.catalog) {
        const struct rvn_catalog_type *t =
            rvn_catalog_find_type(g_render.catalog, g_render.world_ptr->entities[we].type_id);
        if (t && (ascii_ieq(t->name, name) || script_path_stem_ieq(t->imagery, name)))
          return (int32_t)i;
      }
      if (g_render.npcs && script_path_stem_ieq(g_render.npcs[i - 1u].imagery_base, name))
        return (int32_t)i;
    }
  }
  return -1;
}

static int32_t find_script_world_entity(const char *name)
{
  if (!name || !*name || !g_render.world_ptr)
    return -1;
  for (uint32_t i = 0; i < g_render.world_ptr->entity_count; ++i) {
    if (ascii_ieq(g_render.world_ptr->entities[i].name, name))
      return (int32_t)i;
  }
  return -1;
}

static int script_query_get_stat(void *user, const char *actor, const char *stat_name,
                                 int32_t *out_val)
{
  const struct rvn_campaign *camp = user;
  if (!stat_name || !out_val)
    return 0;
  const int32_t idx = find_script_actor(actor);
  if (idx < 0 || !g_render.combatants || (uint32_t)idx >= g_render.combatant_count)
    return 0;
  const struct rvn_combatant *c = &g_render.combatants[idx];
  const struct npc_render_slot *npc = (idx > 0 && g_render.npcs) ? &g_render.npcs[idx - 1] : NULL;
  if (ascii_ieq(stat_name, "HEALTH") || ascii_ieq(stat_name, "HP")) {
    *out_val = (npc && npc->script_deleted) ? 0 : c->hp;
    return 1;
  }
  if (ascii_ieq(stat_name, "MAXHEALTH")) {
    *out_val = c->max_hp;
    return 1;
  }
  if (ascii_ieq(stat_name, "MANA")) {
    *out_val = c->mana;
    return 1;
  }
  if (ascii_ieq(stat_name, "STAMINA") || ascii_ieq(stat_name, "FATIGUE")) {
    *out_val = c->stamina;
    return 1;
  }
  if (ascii_ieq(stat_name, "AGGRESSIVE")) {
    *out_val = npc ? (int32_t)npc->script_aggressive : 0;
    return 1;
  }
  if (ascii_ieq(stat_name, "DELETED") || ascii_ieq(stat_name, "DEAD")) {
    *out_val = (c->hp <= 0 || c->state == RVN_COMBAT_DEAD || (npc && npc->script_deleted)) ? 1 : 0;
    return 1;
  }
  if (ascii_ieq(stat_name, "LEVEL")) {
    *out_val = (idx == 0 && camp) ? (int32_t)camp->sheet.level : 1;
    return 1;
  }
  if (idx == 0 && camp) {
    if (ascii_ieq(stat_name, "GOLD")) {
      *out_val = (int32_t)camp->inv.gold;
      return 1;
    }
    if (ascii_ieq(stat_name, "XP")) {
      *out_val = (int32_t)camp->sheet.xp;
      return 1;
    }
  }
  return 0;
}

static int script_query_get_pos(void *user, const char *actor,
                                int32_t *x, int32_t *y, int32_t *z)
{
  (void)user;
  const int32_t idx = find_script_actor(actor);
  if (idx < 0) {
    const int32_t widx = find_script_world_entity(actor);
    if (widx >= 0 && g_render.world_ptr && (uint32_t)widx < g_render.world_ptr->entity_count) {
      *x = g_render.world_ptr->entities[widx].x;
      *y = g_render.world_ptr->entities[widx].y;
      *z = g_render.world_ptr->entities[widx].z;
      return 1;
    }
    return 0;
  }
  if (!g_render.combatants || (uint32_t)idx >= g_render.combatant_count)
    return 0;
  if (idx == 0 && g_render.nav) {
    *x = g_render.nav->walker.x;
    *y = g_render.nav->walker.y;
    *z = g_render.nav->walker.z;
    return 1;
  }
  *x = g_render.combatants[idx].x;
  *y = g_render.combatants[idx].y;
  *z = g_render.combatants[idx].z;
  return 1;
}

static int script_query_get_item(void *user, const char *actor, const char *item_name)
{
  const struct rvn_campaign *camp = user;
  if (!camp || !item_name || !*item_name)
    return 0;
  (void)actor;
  if (ascii_ieq(item_name, "Soul Cleaver") && g_render.combatants &&
      (g_render.combatants[0].weapon_mask & RVN_WM_SWORD) != 0u &&
      g_render.combatants[0].weapon_damage >= 38)
    return 1;
  const struct rvn_item_def *item = rvn_item_catalog_find_name(&camp->items, item_name);
  if (!item)
    return 0;
  int64_t amount = 0;
  for (size_t i = 0; i < camp->inv.bag_count; ++i) {
    if (camp->inv.bag[i].type_id == item->type_id)
      amount += camp->inv.bag[i].count;
  }
  for (size_t s = 0; s < RVN_EQ_SLOTS; ++s) {
    if (camp->inv.equipped_valid[s] && camp->inv.equipped[s].type_id == item->type_id)
      amount += camp->inv.equipped[s].count;
  }
  return amount > (int64_t)INT32_MAX ? INT32_MAX : (int)amount;
}

static int script_resolve_doc_for_area(const struct rvn_script_bank *bank, const char *area_name)
{
  if (!bank || bank->doc_count == 0u)
    return -1;
  if (area_name && *area_name) {
    int d = rvn_script_bank_find_doc(bank, area_name);
    if (d >= 0) return d;
    if (ascii_contains(area_name, "keep")) {
      d = rvn_script_bank_find_doc(bank, "keep");
      if (d >= 0) return d;
    }
    if (ascii_contains(area_name, "ogrok") || ascii_contains(area_name, "arena") ||
        ascii_contains(area_name, "forest")) {
      d = rvn_script_bank_find_doc(bank, "forest");
      if (d >= 0) return d;
    }
    if (ascii_contains(area_name, "town") || ascii_contains(area_name, "misthaven")) {
      d = rvn_script_bank_find_doc(bank, "town");
      if (d >= 0) return d;
    }
    if (ascii_contains(area_name, "crypt")) {
      d = rvn_script_bank_find_doc(bank, "crypt");
      if (d >= 0) return d;
    }
    if (ascii_contains(area_name, "labyrinth")) {
      d = rvn_script_bank_find_doc(bank, "labyrinth");
      if (d >= 0) return d;
    }
    if (ascii_contains(area_name, "arakna") || ascii_contains(area_name, "spider")) {
      d = rvn_script_bank_find_doc(bank, "arakna");
      if (d >= 0) return d;
    }
    if (ascii_contains(area_name, "cave")) {
      d = rvn_script_bank_find_doc(bank, "cave");
      if (d >= 0) return d;
    }
    if (ascii_contains(area_name, "tower")) {
      d = rvn_script_bank_find_doc(bank, "tower");
      if (d >= 0) return d;
    }
  }
  if (g_render.nav) {
    if (g_render.nav->level == 2) return rvn_script_bank_find_doc(bank, "keep");
    if (g_render.nav->level == 1) return rvn_script_bank_find_doc(bank, "town");
    if (g_render.nav->level == 4) return rvn_script_bank_find_doc(bank, "arakna");
    if (g_render.nav->level == 3) return rvn_script_bank_find_doc(bank, "cave");
    if (g_render.nav->level == 5) return rvn_script_bank_find_doc(bank, "tower");
    if (g_render.nav->level >= 50) return rvn_script_bank_find_doc(bank, "labyrinth");
    if (g_render.nav->level >= 41 && g_render.nav->level <= 49)
      return rvn_script_bank_find_doc(bank, "forest");
  }
  return -1;
}

static void script_enqueue_ev(const struct rvn_script_event *ev, uint32_t trig_idx)
{
  uint32_t next = (g_render.script_ev_tail + 1u) % RVN_SCRIPT_MAX_EVENTS;
  if (next == g_render.script_ev_head)
    return;
  g_render.script_ev_q[g_render.script_ev_tail] = *ev;
  g_render.script_ev_trig[g_render.script_ev_tail] = trig_idx;
  g_render.script_ev_tail = next;
}

static uint32_t script_queue_free(void)
{
  return (RVN_SCRIPT_MAX_EVENTS - 1u) - ((g_render.script_ev_tail - g_render.script_ev_head) % RVN_SCRIPT_MAX_EVENTS);
}

static void script_apply_event(struct rvn_campaign *camp, uint32_t trig_idx,
                               const struct rvn_script_event *ev)
{
  if (!camp || !ev)
    return;
  const int32_t idx = find_script_actor(ev->actor);
  const int32_t widx = (idx < 0) ? find_script_world_entity(ev->actor) : -1;
  struct npc_render_slot *npc = (idx > 0 && g_render.npcs) ? &g_render.npcs[idx - 1] : NULL;
  struct rvn_combatant *act =
      (idx >= 0 && g_render.combatants && (uint32_t)idx < g_render.combatant_count)
          ? &g_render.combatants[idx] : NULL;

  switch (ev->kind) {
  case RVN_SCRIPT_EV_CONTROL:
    g_render.script_control_locked = ev->value ? 0u : 1u;
    if (!g_render.script_control_locked) {
      g_render.script_cam_override = 0u;
      rvn_vfx_stop_tag(g_render.vfx, "gvortex");
    }
    break;

  case RVN_SCRIPT_EV_SAY: {
    const char *txt = rvn_campaign_dialog_text(camp, ev->text);
    if (!txt || !*txt)
      txt = ev->text;
    const char *speaker = (ev->actor[0] ? ev->actor : "");
    if (idx > 0 && act && g_render.world_ptr && g_render.catalog && act->world_entity < g_render.world_ptr->entity_count) {
      const struct rvn_catalog_type *st = rvn_catalog_find_type(g_render.catalog, g_render.world_ptr->entities[act->world_entity].type_id);
      if (st && st->name[0])
        speaker = st->name;
    }
    snprintf(g_render.script_speaker, sizeof g_render.script_speaker, "%s",
             (idx == 0) ? "Locke" : speaker);
    if (npc && npc->imagery_base[0])
      snprintf(g_render.script_speaker_model, sizeof g_render.script_speaker_model,
               "%s", npc->imagery_base);
    else
      g_render.script_speaker_model[0] = '\0';
    snprintf(g_render.script_say_text, sizeof g_render.script_say_text, "%s", txt ? txt : "");
    size_t slen = strlen(g_render.script_say_text);
    uint32_t dur = 50u + (uint32_t)(slen * 2u);
    if (dur < 70u) dur = 70u;
    if (dur > 180u) dur = 180u;
    g_render.script_say_ticks = ev->nowait ? 60u : dur;
    break;
  }

  case RVN_SCRIPT_EV_GOTO: {
    int32_t tx = ev->x, ty = ev->y;
    if (ev->value == 1 && ev->key[0]) {
      int32_t ridx = find_script_actor(ev->key);
      if (ridx == 0 && g_render.nav) {
        tx += g_render.nav->walker.x;
        ty += g_render.nav->walker.y;
      } else if (ridx > 0 && g_render.combatants && (uint32_t)ridx < g_render.combatant_count) {
        tx += g_render.combatants[ridx].x;
        ty += g_render.combatants[ridx].y;
      } else {
        const int32_t rwidx = find_script_world_entity(ev->key);
        if (rwidx >= 0 && g_render.world_ptr && (uint32_t)rwidx < g_render.world_ptr->entity_count) {
          tx += g_render.world_ptr->entities[rwidx].x;
          ty += g_render.world_ptr->entities[rwidx].y;
        }
      }
    }
    if (idx == 0 && g_render.nav) {
      g_render.script_hero_walk = 1u;
      g_render.script_hero_walk_x = tx;
      g_render.script_hero_walk_y = ty;
      g_render.script_walk_timeout = 90u;
      rvn_nav_set_goal(g_render.nav, tx, ty);
    } else if (npc) {
      npc->script_walk_active = 1u;
      npc->script_walk_blocking = ev->nowait ? 0u : 1u;
      npc->script_walk_x = tx;
      npc->script_walk_y = ty;
      npc->script_walk_timeout = 150u;
    }
    break;
  }

  case RVN_SCRIPT_EV_POS:
  case RVN_SCRIPT_EV_MOVE:
    if (ascii_ieq(ev->actor, "gvortex") || ascii_ieq(ev->actor, "irisflare")) {
      rvn_vfx_move_tag(g_render.vfx, ev->actor, ev->x, ev->y, ev->z,
                       ev->kind == RVN_SCRIPT_EV_MOVE);
      break;
    }
    if (idx == 0 && g_render.nav) {
      int32_t nx = ev->kind == RVN_SCRIPT_EV_MOVE ? g_render.nav->walker.x + ev->x : ev->x;
      int32_t ny = ev->kind == RVN_SCRIPT_EV_MOVE ? g_render.nav->walker.y + ev->y : ev->y;
      int32_t nz = ev->kind == RVN_SCRIPT_EV_MOVE ? g_render.nav->walker.z + ev->z : ev->z;
      const int32_t target_lvl = (ev->kind == RVN_SCRIPT_EV_POS && ev->value >= 0) ? ev->value : g_render.nav->level;
      if (target_lvl != g_render.nav->level) {
        switch_world_level(target_lvl, nx, ny, nz);
      } else if (spawn_nav(g_render.nav, g_render.walkmap, target_lvl, nx, ny, nz) != RVN_WALK_OK) {
        g_render.nav->walker.x = nx; g_render.nav->walker.y = ny; g_render.nav->walker.z = nz;
      }
      if (g_render.combatants) {
        g_render.combatants[0].x = g_render.nav->walker.x;
        g_render.combatants[0].y = g_render.nav->walker.y;
        g_render.combatants[0].z = g_render.nav->walker.z;
      }
    } else if (act) {
      if (ev->kind == RVN_SCRIPT_EV_MOVE) {
        act->x += ev->x; act->y += ev->y; act->z += ev->z;
      } else {
        act->x = ev->x; act->y = ev->y; act->z = ev->z;
      }
    }
    break;

  case RVN_SCRIPT_EV_PIVOT: {
    float yaw = 0.0f;
    int have_yaw = 0;
    if (ascii_ieq(ev->key, "OBJECT")) {
      const int32_t tidx = find_script_actor(ev->text);
      int32_t ax = 0, ay = 0, bx = 0, by = 0;
      if (idx == 0 && g_render.nav) { ax = g_render.nav->walker.x; ay = g_render.nav->walker.y; }
      else if (act) { ax = act->x; ay = act->y; }
      if (tidx == 0 && g_render.nav) { bx = g_render.nav->walker.x; by = g_render.nav->walker.y; }
      else if (tidx > 0 && g_render.combatants) {
        bx = g_render.combatants[tidx].x;
        by = g_render.combatants[tidx].y;
      }
      if (tidx >= 0 && (bx != ax || by != ay)) {
        yaw = yaw_from_world_delta((float)(bx - ax), (float)(by - ay));
        have_yaw = 1;
      }
    } else {
      yaw = (float)(ev->value & 255) * (6.28318530717958647692f / 256.0f);
      have_yaw = 1;
    }
    if (have_yaw) {
      if (idx == 0) g_render.hero_target_yaw[0] = yaw;
      else if (npc) { npc->target_yaw = yaw; npc->target_yaw_init = 1u; }
    }
    break;
  }

  case RVN_SCRIPT_EV_TRY:
    if (npc) {
      snprintf(npc->script_anim, sizeof npc->script_anim, "%.31s", ev->key);
      npc->script_anim_ticks = 48u;
    } else if (idx == 0) {
      snprintf(g_render.script_hero_anim, sizeof g_render.script_hero_anim, "%.31s", ev->key);
      g_render.script_hero_anim_ticks = ascii_ieq(ev->key, "resurrect") ? 115u : 48u;
    }
    break;

  case RVN_SCRIPT_EV_DELETE:
    if (npc) {
      npc->script_deleted = 1u;
      npc->script_aggressive = 0u;
    } else if (widx >= 0 && g_render.placements) {
      g_render.placements[widx].imagery = NULL;
      g_render.placements[widx].bound = NULL;
    }
    break;

  case RVN_SCRIPT_EV_TOGGLE:
    if (ascii_ieq(ev->key, "PAUSE")) {
      rvn_campaign_set_trigger_paused(camp, trig_idx, ev->value == 0 ? 0 : 1);
    } else if (ascii_ieq(ev->key, "INVISIBLE")) {
      if (npc) {
        npc->script_invisible = (ev->value < 0) ? (uint8_t)!npc->script_invisible : (uint8_t)(ev->value != 0);
      } else if (idx == 0) {
        g_render.script_hero_invisible = (ev->value >= 0) ? (uint8_t)(ev->value != 0) : 0u;
      } else if (widx >= 0 && g_render.placements) {
        if (ev->value != 0) {
          g_render.placements[widx].imagery = NULL;
          g_render.placements[widx].bound = NULL;
        }
      }
    } else if (ascii_ieq(ev->key, "NOWALK")) {
      if (widx >= 0 && ev->value == 0 && g_render.placements) {
        g_render.placements[widx].imagery = NULL;
        g_render.placements[widx].bound = NULL;
      }
    }
    break;

  case RVN_SCRIPT_EV_STAT:
    if (npc && ascii_ieq(ev->key, "AGGRESSIVE")) {
      npc->script_aggressive = (ev->value != 0) ? 1u : 0u;
      npc->script_passive = npc->script_aggressive ? 0u : 1u;
    } else if (widx >= 0 && ascii_ieq(ev->key, "LOCKED") && ev->value == 0 && g_render.placements) {
      g_render.placements[widx].imagery = NULL;
      g_render.placements[widx].bound = NULL;
    } else if (act && (ascii_ieq(ev->key, "HEALTH") || ascii_ieq(ev->key, "HP"))) {
      act->hp = ev->value;
    } else if (idx == 0 && ascii_ieq(ev->key, "XP")) {
      camp->sheet.xp = (uint32_t)(ev->value > 0 ? ev->value : 0);
    }
    break;

  case RVN_SCRIPT_EV_STATE:
    if (widx >= 0 && ascii_contains(ev->text, "opening") && g_render.placements) {
      g_render.placements[widx].imagery = NULL;
      g_render.placements[widx].bound = NULL;
    }
    break;

  case RVN_SCRIPT_EV_FIGHT:
    if (npc) {
      npc->script_aggressive = 1u;
      npc->script_passive = 0u;
    }
    break;

  case RVN_SCRIPT_EV_INV: {
    if (idx != 0) break;
    if (ascii_ieq(ev->key, "GIVEWEAPONS")) {
      if (g_render.combatants) {
        g_render.combatants[0].weapon_mask |= RVN_WM_SWORD;
        if (g_render.combatants[0].weapon_damage < 38)
          g_render.combatants[0].weapon_damage = 38;
      }
      if (g_render.runtime) {
        snprintf(g_render.runtime->toast, sizeof g_render.runtime->toast, "Received Soul Cleaver");
        g_render.runtime->toast_ticks = 180u;
      }
      break;
    }
    char iname[128];
    snprintf(iname, sizeof iname, "%s", ev->text);
    char *p = iname;
    while (*p == ' ' || *p == '"') p++;
    char *end = p + strlen(p);
    while (end > p && (end[-1] == ' ' || end[-1] == '"')) end--;
    *end = '\0';
    const struct rvn_item_def *it = rvn_item_catalog_find_name(&camp->items, p);
    if (it) {
      if (ev->value >= 0) rvn_inv_add(&camp->inv, &camp->items, it->type_id, 1u);
      else rvn_inv_remove(&camp->inv, it->type_id, 1u);
    }
    if (ev->value >= 0 && ascii_contains(p, "soul cleaver")) {
      if (g_render.combatants) {
        g_render.combatants[0].weapon_mask |= RVN_WM_SWORD;
        if (g_render.combatants[0].weapon_damage < 38)
          g_render.combatants[0].weapon_damage = 38;
      }
      if (p[0] && g_render.runtime) {
        snprintf(g_render.runtime->toast, sizeof g_render.runtime->toast,
                 "Received %s", p);
        g_render.runtime->toast_ticks = 180u;
      }
    }
    break;
  }

  case RVN_SCRIPT_EV_ADD:
    if (g_render.vfx && (ascii_contains(ev->text, "gvortex") || ascii_contains(ev->text, "irisflare"))) {
      const int is_iris = ascii_contains(ev->text, "irisflare");
      const int32_t def_x = g_render.nav ? g_render.nav->walker.x : 1207;
      const int32_t def_y = g_render.nav ? g_render.nav->walker.y : 547;
      const int32_t def_z = g_render.nav ? g_render.nav->walker.z : 17;
      struct rvn_vfx_spawn_params vp = {
        .kind = RVN_VFX_NORMAL,
        .x = ev->x ? ev->x : def_x,
        .y = ev->y ? ev->y : def_y,
        .z = ev->z ? ev->z : def_z,
        .yaw_rad = 0.0f,
        .scale_mul = is_iris ? 1.0f : 0.72f,
        .frame_rate = is_iris ? 1.0f : 2.0f,
        .max_ticks = is_iris ? 72u : 0u,
        .has_light = 1u,
        .force_no_ztest = 1u,
        .light_r = is_iris ? 120u : 64u,
        .light_g = is_iris ? 200u : 240u,
        .light_b = is_iris ? 255u : 96u,
        .light_intensity = is_iris ? 180u : 210u,
        .light_radius = is_iris ? 240u : 300u,
        .light_mult = is_iris ? 20u : 18u
      };
      snprintf(vp.model_path, sizeof vp.model_path, "%s",
               is_iris ? "Imagery/Misc/irisflare.i3d" : "Imagery/Magic/gvortex.I3D");
      snprintf(vp.state_name, sizeof vp.state_name, "%s", is_iris ? "STILL" : "start");
      snprintf(vp.tag, sizeof vp.tag, "%s", is_iris ? "irisflare" : "gvortex");
      (void)rvn_vfx_spawn(g_render.vfx, &vp);
    } else if (g_render.vfx && ev->text[0] && rvn_vfx_has_model(g_render.vfx, ev->text)) {
      const int32_t def_x = g_render.nav ? g_render.nav->walker.x : 0;
      const int32_t def_y = g_render.nav ? g_render.nav->walker.y : 0;
      const int32_t def_z = g_render.nav ? g_render.nav->walker.z : 0;
      struct rvn_vfx_spawn_params vp = {
        .x = ev->x ? ev->x : def_x, .y = ev->y ? ev->y : def_y, .z = ev->z ? ev->z : def_z,
        .scale_mul = 1.0f, .frame_rate = 1.0f, .max_ticks = 90u
      };
      snprintf(vp.model_path, sizeof vp.model_path, "%.127s", ev->text);
      (void)rvn_vfx_spawn(g_render.vfx, &vp);
    }
    break;

  case RVN_SCRIPT_EV_SCROLLTO:
  case RVN_SCRIPT_EV_CENTERON:
    if (ev->value == 1) {
      g_render.script_cam_override = 1u;
      g_render.script_cam_x = ev->x;
      g_render.script_cam_y = ev->y;
    } else {
      const int32_t tidx = find_script_actor(ev->actor);
      if (tidx == 0) {
        g_render.script_cam_override = 0u;
      } else if (tidx > 0 && g_render.combatants) {
        g_render.script_cam_override = 1u;
        g_render.script_cam_x = g_render.combatants[tidx].x;
        g_render.script_cam_y = g_render.combatants[tidx].y;
      }
    }
    break;

  case RVN_SCRIPT_EV_FADE_CHAR:
    if (idx == 0)
      g_render.script_hero_invisible = (ev->value == 0) ? 1u : 0u;
    else if (npc)
      npc->script_invisible = (ev->value == 0) ? 1u : 0u;
    break;

  case RVN_SCRIPT_EV_COMBAT:
    if (idx == 0 && !ev->value && g_render.combatants)
      g_render.combatants[0].state = RVN_COMBAT_IDLE;
    break;

  case RVN_SCRIPT_EV_STOP:
    if (idx == 0 && g_render.nav) {
      rvn_nav_clear_goal(g_render.nav);
      g_render.script_hero_walk = 0u;
    } else if (npc) {
      npc->script_walk_active = 0u;
    }
    break;

  case RVN_SCRIPT_EV_PLAYMOVIE:
    if (g_render.runtime && ev->key[0]) {
      (void)rvn_app_runtime_play_movie(g_render.runtime, ev->key);
    }
    break;

  case RVN_SCRIPT_EV_COMMAND:
    if (ascii_ieq(ev->key, "ENDGAME") && g_render.runtime) {
      g_render.script_control_locked = 0u;
      g_render.script_cam_override = 0u;
      rvn_vfx_stop_tag(g_render.vfx, "gvortex");
      rvn_campaign_set_trigger_paused(camp, trig_idx, 1);
      snprintf(g_render.runtime->toast, sizeof g_render.runtime->toast, "%s", "Ahkuilon Saved!");
      g_render.runtime->toast_ticks = 240u;
      rvn_screen_replace(&g_render.runtime->screen, RVN_SCREEN_MAIN_MENU);
    } else if (ascii_ieq(ev->key, "EQUIP")) {
      if (idx == 0 && g_render.combatants && ascii_contains(ev->text, "sword")) {
        g_render.combatants[0].weapon_mask |= RVN_WM_SWORD;
        if (g_render.combatants[0].weapon_damage < 24)
          g_render.combatants[0].weapon_damage = 24;
      }
    } else if (ascii_ieq(ev->key, "UNEQUIP")) {
      if (idx == 0 && g_render.combatants && g_render.combatants[0].weapon_damage <= 24)
        g_render.combatants[0].weapon_mask &= ~RVN_WM_SWORD;
    } else if (ascii_ieq(ev->key, "PLAYERLEVEL")) {
      if (idx == 0) {
        int lv = atoi(ev->text);
        if (lv >= 1 && lv <= 99) camp->sheet.level = (uint32_t)lv;
      }
    } else if (ascii_ieq(ev->key, "BURN")) {
      if (act) {
        act->hp -= 8; if (act->hp < 1) act->hp = 1;
        if (npc) { snprintf(npc->script_anim, sizeof npc->script_anim, "impact"); npc->script_anim_ticks = 24u; }
        else if (idx == 0) { snprintf(g_render.script_hero_anim, sizeof g_render.script_hero_anim, "impact"); g_render.script_hero_anim_ticks = 24u; }
        if (g_render.vfx) {
          struct rvn_vfx_spawn_params vp = {
            .x = act->x, .y = act->y, .z = script_clamp_i32((int64_t)act->z + 24),
            .scale_mul = 1.0f, .frame_rate = 1.0f, .max_ticks = 45u,
            .has_light = 1u, .light_r = 255u, .light_g = 120u, .light_b = 20u,
            .light_intensity = 180u, .light_radius = 180u, .light_mult = 18u
          };
          snprintf(vp.model_path, sizeof vp.model_path, "%s", "Imagery/Magic/burnbabyburn.i3d");
          (void)rvn_vfx_spawn(g_render.vfx, &vp);
        }
      }
    } else if (ascii_ieq(ev->key, "CAST")) {
      if (npc) { snprintf(npc->script_anim, sizeof npc->script_anim, "invoke1"); npc->script_anim_ticks = 32u; }
      else if (idx == 0) { snprintf(g_render.script_hero_anim, sizeof g_render.script_hero_anim, "invoke1"); g_render.script_hero_anim_ticks = 32u; }
      if (g_render.vfx) {
        char vpath[128];
        enum rvn_spell_vfx_mode vmode = RVN_SPELL_VFX_NORMAL;
        rvn_spell_resolve_vfx(NULL, NULL, ev->text[0] ? ev->text : ev->key, vpath, sizeof vpath, &vmode);
        int32_t sx = act ? act->x : (g_render.nav ? g_render.nav->walker.x : 0);
        int32_t sy = act ? act->y : (g_render.nav ? g_render.nav->walker.y : 0);
        int32_t sz = act ? act->z : (g_render.nav ? g_render.nav->walker.z : 0);
        int32_t tx = (idx > 0 && g_render.nav) ? g_render.nav->walker.x : script_clamp_i32((int64_t)sx + 64);
        int32_t ty = (idx > 0 && g_render.nav) ? g_render.nav->walker.y : script_clamp_i32((int64_t)sy + 64);
        int32_t tz = (idx > 0 && g_render.nav) ? g_render.nav->walker.z : sz;
        struct rvn_vfx_spawn_params vp = {
          .kind = (vmode == RVN_SPELL_VFX_PROJECTILE) ? RVN_VFX_PROJECTILE
                : (vmode == RVN_SPELL_VFX_BEAM) ? RVN_VFX_BEAM : RVN_VFX_NORMAL,
          .x = sx, .y = sy, .z = script_clamp_i32((int64_t)sz + 32),
          .target_x = tx, .target_y = ty, .target_z = script_clamp_i32((int64_t)tz + 32),
          .scale_mul = 1.0f, .frame_rate = 1.0f, .max_ticks = 45u,
          .has_light = 1u, .light_r = 140u, .light_g = 190u, .light_b = 255u,
          .light_intensity = 180u, .light_radius = 220u, .light_mult = 16u
        };
        snprintf(vp.model_path, sizeof vp.model_path, "%.127s", vpath);
        (void)rvn_vfx_spawn(g_render.vfx, &vp);
      }
    } else if (ascii_ieq(ev->key, "GET")) {
      if (idx == 0) {
        const struct rvn_item_def *it = rvn_item_catalog_find_name(&camp->items, ev->text);
        if (it) rvn_inv_add(&camp->inv, &camp->items, it->type_id, 1u);
        snprintf(g_render.script_hero_anim, sizeof g_render.script_hero_anim, "pickup");
        g_render.script_hero_anim_ticks = 24u;
      }
    }
    break;

  default:
    break;
  }
}

static int script_always_owner_on_level(void *user, const char *owner)
{
  (void)user;
  if (!owner || !*owner || ascii_ieq(owner, "player"))
    return 1;
  return find_script_actor(owner) >= 0 || find_script_world_entity(owner) >= 0;
}

static int script_resolve_current_doc(struct rvn_campaign *camp)
{
  const struct rvn_catalog_area *area = g_render.catalog ?
      rvn_catalog_find_area(g_render.catalog, g_render.nav->level,
                            g_render.nav->walker.x, g_render.nav->walker.y) : NULL;
  const char *aname = (area && area->name[0]) ? area->name : g_render.spawn_loc_name;
  int doc = (area && area->script[0])
      ? rvn_script_bank_find_doc(&camp->scripts, area->script)
      : -1;
  if (doc < 0)
    doc = script_resolve_doc_for_area(&camp->scripts, aname);
  return doc;
}

static void script_live_tick(void)
{
  struct rvn_app_runtime *rt = g_render.runtime;
  if (!g_render.have_spawn || !g_render.nav || !rt || !rt->campaign ||
      rt->coop_active || rt->endless_ready)
    return;
  struct rvn_campaign *camp = rt->campaign;
  if (rt->movie != NULL)
    return;
  int doc = script_resolve_current_doc(camp);
  g_render.script_doc_idx = doc;
  rvn_campaign_sync_always_doc_filtered(camp, doc, script_always_owner_on_level, NULL);

  if (g_render.script_hero_anim_ticks > 0u)
    g_render.script_hero_anim_ticks--;
  if (g_render.script_advance_req) {
    g_render.script_advance_req = 0u;
    g_render.script_say_ticks = 0u;
  } else if (g_render.script_say_ticks > 0u) {
    g_render.script_say_ticks--;
  }
  if (g_render.script_choose_req && camp->vm.state == RVN_SCRIPT_VM_WAIT_RESPONSE) {
    g_render.script_choose_req = 0u;
    if (g_render.script_choose_idx >= 0 &&
        (uint32_t)g_render.script_choose_idx < camp->vm.choice_count) {
      rvn_script_vm_choose(&camp->vm, (uint32_t)g_render.script_choose_idx);
      g_render.script_choice_focus = 0;
    }
  }
  if (g_render.script_hero_walk) {
    const int64_t dx = (int64_t)g_render.script_hero_walk_x - g_render.nav->walker.x;
    const int64_t dy = (int64_t)g_render.script_hero_walk_y - g_render.nav->walker.y;
    if (dx * dx + dy * dy <= 32 * 32 || g_render.script_walk_timeout == 0u ||
        --g_render.script_walk_timeout == 0u) {
      g_render.script_hero_walk = 0u;
      rvn_nav_clear_goal(g_render.nav);
    } else {
      rvn_nav_set_goal(g_render.nav, g_render.script_hero_walk_x, g_render.script_hero_walk_y);
    }
  }

  int npc_walking = 0;
  for (uint32_t i = 1; i < g_render.combatant_count && g_render.npcs; ++i) {
    struct npc_render_slot *npc = &g_render.npcs[i - 1u];
    if (npc->script_walk_active) {
      if (npc->script_walk_timeout == 0u || --npc->script_walk_timeout == 0u) {
        npc->script_walk_active = 0u;
        npc->script_walk_blocking = 0u;
      } else if (npc->script_walk_blocking) {
        npc_walking = 1;
      }
    }
  }

  const struct rvn_script_query_ctx qctx = {
    .user = camp,
    .get_item_amount = script_query_get_item,
    .get_actor_stat = script_query_get_stat,
    .get_actor_pos = script_query_get_pos
  };

  rvn_campaign_step_always(camp, &qctx);
  for (uint32_t i = 0; i < camp->always_count; ++i) {
    struct rvn_script_vm *avm = &camp->always_vms[i];
    for (uint32_t e = 0; e < avm->event_count; ++e) {
      const struct rvn_script_event *ev = &avm->events[e];
      const int bg_ok = avm->control_enabled &&
          (ev->kind == RVN_SCRIPT_EV_GOTO || ev->kind == RVN_SCRIPT_EV_PIVOT ||
           ev->kind == RVN_SCRIPT_EV_TRY || ev->kind == RVN_SCRIPT_EV_STOP ||
           ev->kind == RVN_SCRIPT_EV_STATE || ev->kind == RVN_SCRIPT_EV_STAT ||
           ev->kind == RVN_SCRIPT_EV_TOGGLE || ev->kind == RVN_SCRIPT_EV_FIGHT ||
           ev->kind == RVN_SCRIPT_EV_COMBAT);
      if (bg_ok) {
        struct rvn_script_event imm = *ev;
        imm.nowait = 1u;
        script_apply_event(camp, camp->always_trig_idx[i], &imm);
      } else if (script_queue_free() > 4u) {
        script_enqueue_ev(ev, camp->always_trig_idx[i]);
      }
    }
    rvn_script_vm_clear_events(avm);
  }

  while (g_render.script_ev_head != g_render.script_ev_tail) {
    if (g_render.script_say_ticks > 0u || g_render.script_hero_walk || npc_walking)
      break;
    const struct rvn_script_event ev = g_render.script_ev_q[g_render.script_ev_head];
    const uint32_t tidx = g_render.script_ev_trig[g_render.script_ev_head];
    g_render.script_ev_head = (g_render.script_ev_head + 1u) % RVN_SCRIPT_MAX_EVENTS;
    script_apply_event(camp, tidx, &ev);
    if (!ev.nowait && (ev.kind == RVN_SCRIPT_EV_SAY || ev.kind == RVN_SCRIPT_EV_GOTO))
      break;
  }

  if (g_render.script_doc_idx < 0) {
    doc = script_resolve_current_doc(camp);
    g_render.script_doc_idx = doc;
    rvn_campaign_sync_always_doc_filtered(camp, doc, script_always_owner_on_level, NULL);
  }

  if (g_render.script_say_ticks > 0u || g_render.script_hero_walk || npc_walking ||
      g_render.script_ev_head != g_render.script_ev_tail)
    return;

  if (camp->vm.state == RVN_SCRIPT_VM_IDLE || camp->vm.state == RVN_SCRIPT_VM_DONE) {
    if (doc >= 0) {
      static const int32_t z_probes[] = {0, -4, 4, -8, 8, -12, 12, -16, 16};
      size_t found = 0;
      const struct rvn_script_trigger *trig = NULL;
      for (size_t zp = 0; zp < sizeof z_probes / sizeof z_probes[0] && !trig; ++zp) {
        trig = rvn_script_bank_find_cube_doc(
            &camp->scripts, doc, "player",
            g_render.nav->walker.x, g_render.nav->walker.y,
            g_render.nav->walker.z + z_probes[zp], 0u, &found);
      }
      if (!trig) {
        g_render.script_last_cube_valid = 0u;
      } else if (!rvn_campaign_is_trigger_paused(camp, found) &&
                 (!g_render.script_last_cube_valid || g_render.script_last_cube != (uint32_t)found)) {
        if (rvn_script_vm_start(&camp->vm, trig) == RVN_SCRIPT_OK) {
          g_render.script_active_trig = (uint32_t)found;
          g_render.script_last_cube = (uint32_t)found;
          g_render.script_last_cube_valid = 1u;
        }
      }
    }
  }

  if (camp->vm.state == RVN_SCRIPT_VM_RUNNING ||
      camp->vm.state == RVN_SCRIPT_VM_WAIT_TICKS ||
      camp->vm.state == RVN_SCRIPT_VM_WAIT_FADE) {
    rvn_script_vm_clear_events(&camp->vm);
    rvn_script_vm_step(&camp->vm, &qctx);
    for (uint32_t e = 0; e < camp->vm.event_count; ++e)
      script_enqueue_ev(&camp->vm.events[e], g_render.script_active_trig);
    rvn_script_vm_clear_events(&camp->vm);
  }
}

static int script_live_on_event(const SDL_Event *event)
{
  struct rvn_app_runtime *rt = g_render.runtime;
  if (!event || !rt || !rt->campaign || rt->coop_active || rt->endless_ready)
    return 0;
  const int wait_choice = rt->campaign->vm.state == RVN_SCRIPT_VM_WAIT_RESPONSE &&
      rt->campaign->vm.choice_count > 0u;
  if (g_render.script_say_ticks == 0u && !wait_choice)
    return 0;

  if (event->type == SDL_KEYDOWN) {
    const SDL_Keycode sym = event->key.keysym.sym;
    if (wait_choice) {
      const uint32_t n = rt->campaign->vm.choice_count;
      if (sym >= SDLK_1 && sym <= SDLK_8) {
        const uint32_t idx = (uint32_t)(sym - SDLK_1);
        if (idx < n) {
          g_render.script_choose_idx = (int32_t)idx;
          g_render.script_choose_req = 1u;
          g_render.script_advance_req = 1u;
          return 1;
        }
      } else if (sym == SDLK_UP) {
        g_render.script_choice_focus = (g_render.script_choice_focus > 0)
            ? g_render.script_choice_focus - 1 : (int32_t)(n - 1u);
        return 1;
      } else if (sym == SDLK_DOWN) {
        g_render.script_choice_focus = (g_render.script_choice_focus + 1) % (int32_t)n;
        return 1;
      } else if (sym == SDLK_RETURN || sym == SDLK_KP_ENTER || sym == SDLK_SPACE) {
        g_render.script_choose_idx = g_render.script_choice_focus;
        g_render.script_choose_req = 1u;
        g_render.script_advance_req = 1u;
        return 1;
      }
    } else if (sym == SDLK_SPACE || sym == SDLK_RETURN || sym == SDLK_KP_ENTER) {
      g_render.script_advance_req = 1u;
      return 1;
    }
  } else if (event->type == SDL_MOUSEBUTTONDOWN && event->button.button == SDL_BUTTON_LEFT) {
    if (wait_choice) {
      g_render.script_choose_idx = g_render.script_choice_focus;
      g_render.script_choose_req = 1u;
    }
    g_render.script_advance_req = 1u;
    return 1;
  }
  return 0;
}

static void script_live_draw_overlay(struct rvn_app_runtime *rt, struct rvn_frame *fb)
{
  if (!rt || !rt->campaign || !fb)
    return;
  if (rt->campaign->vm.fade_alpha > 0u)
    rvn_ui_draw_rect(fb, 0, 0, (int32_t)fb->w, (int32_t)fb->h,
                     0, 0, 0, rt->campaign->vm.fade_alpha);
  const int wait_choice = rt->campaign->vm.state == RVN_SCRIPT_VM_WAIT_RESPONSE &&
      rt->campaign->vm.choice_count > 0u;
  if (rt->hud_art && (g_render.script_say_ticks > 0u || wait_choice)) {
    struct rvn_hud_dialogue dlg = {0};
    dlg.speaker_name = g_render.script_speaker[0] ? g_render.script_speaker : NULL;
    dlg.speaker_model_path = g_render.script_speaker_model[0] ? g_render.script_speaker_model : NULL;
    dlg.text = g_render.script_say_text[0] ? g_render.script_say_text : NULL;
    if (wait_choice) {
      uint32_t n = rt->campaign->vm.choice_count;
      if (n > 8u) n = 8u;
      dlg.choice_count = n;
      dlg.choice_focus = g_render.script_choice_focus;
      for (uint32_t i = 0; i < n; ++i) {
        const char *ct = rvn_campaign_dialog_text(rt->campaign, rt->campaign->vm.choices[i].cue);
        dlg.choices[i] = (ct && *ct) ? ct : rt->campaign->vm.choices[i].cue;
      }
    }
    rvn_hud_art_draw_dialogue(rt->hud_art, fb,
                              g_render.have_hud_font ? &g_render.hud_font : NULL,
                              g_render.actor3d, &dlg);
  }
}

static int script_live_try_interact(void)
{
  if (!g_render.have_spawn || !g_render.nav || !g_render.world_ptr || !g_render.runtime ||
      !g_render.runtime->campaign || g_render.runtime->coop_active ||
      g_render.runtime->endless_ready || g_render.script_control_locked)
    return 0;
  struct rvn_campaign *camp = g_render.runtime->campaign;
  if (camp->vm.state != RVN_SCRIPT_VM_IDLE && camp->vm.state != RVN_SCRIPT_VM_DONE)
    return 0;
  const struct rvn_catalog_area *area = g_render.catalog ?
      rvn_catalog_find_area(g_render.catalog, g_render.nav->level,
                            g_render.nav->walker.x, g_render.nav->walker.y) : NULL;
  const char *aname = (area && area->name[0]) ? area->name : g_render.spawn_loc_name;
  int doc_idx = (area && area->script[0])
      ? rvn_script_bank_find_doc(&camp->scripts, area->script)
      : -1;
  if (doc_idx < 0)
    doc_idx = script_resolve_doc_for_area(&camp->scripts, aname);

  int64_t best_d2 = (int64_t)144 * 144 + 1;
  size_t best_trig = SIZE_MAX;

  for (uint32_t i = 1; i < g_render.combatant_count && g_render.npcs; ++i) {
    if (g_render.npcs[i - 1u].script_deleted || g_render.npcs[i - 1u].script_invisible ||
        g_render.combatants[i].hp <= 0)
      continue;
    const int64_t dx = (int64_t)g_render.combatants[i].x - g_render.nav->walker.x;
    const int64_t dy = (int64_t)g_render.combatants[i].y - g_render.nav->walker.y;
    const int64_t d2 = dx * dx + dy * dy;
    if (d2 >= best_d2) continue;

    const uint32_t we = g_render.combatants[i].world_entity;
    const char *ename = (we < g_render.world_ptr->entity_count) ? g_render.world_ptr->entities[we].name : "";
    const struct rvn_catalog_type *tp = (we < g_render.world_ptr->entity_count && g_render.catalog)
        ? rvn_catalog_find_type(g_render.catalog, g_render.world_ptr->entities[we].type_id) : NULL;
    const char *tname = tp ? tp->name : "";
    const char *cname = g_render.combatants[i].name;
    const char *ibase = g_render.npcs[i - 1u].imagery_base;

    for (size_t t = 0; t < camp->scripts.trigger_count; ++t) {
      const struct rvn_script_trigger *tr = &camp->scripts.triggers[t];
      if (doc_idx >= 0 && tr->doc_index != (uint32_t)doc_idx) continue;
      if (tr->kind != RVN_SCRIPT_TRIG_DIALOG || rvn_campaign_is_trigger_paused(camp, t))
        continue;
      if ((ename[0] && ascii_ieq(tr->owner, ename)) ||
          (tname[0] && ascii_ieq(tr->owner, tname)) ||
          (cname[0] && ascii_ieq(tr->owner, cname)) ||
          (ibase[0] && script_path_stem_ieq(ibase, tr->owner))) {
        best_d2 = d2;
        best_trig = t;
        break;
      }
    }
  }

  for (uint32_t i = 0; i < g_render.world_ptr->entity_count && g_render.placements; ++i) {
    const char *ename = g_render.world_ptr->entities[i].name;
    if (!g_render.placements[i].imagery || !ename[0])
      continue;
    const int64_t dx = (int64_t)g_render.world_ptr->entities[i].x - g_render.nav->walker.x;
    const int64_t dy = (int64_t)g_render.world_ptr->entities[i].y - g_render.nav->walker.y;
    const int64_t d2 = dx * dx + dy * dy;
    if (d2 >= best_d2) continue;

    for (size_t t = 0; t < camp->scripts.trigger_count; ++t) {
      const struct rvn_script_trigger *tr = &camp->scripts.triggers[t];
      if (doc_idx >= 0 && tr->doc_index != (uint32_t)doc_idx) continue;
      if ((tr->kind != RVN_SCRIPT_TRIG_DIALOG &&
           tr->kind != RVN_SCRIPT_TRIG_USE &&
           tr->kind != RVN_SCRIPT_TRIG_ACTIVATE) ||
          rvn_campaign_is_trigger_paused(camp, t))
        continue;
      if (ascii_ieq(tr->owner, ename) || ascii_ieq(tr->subject, ename)) {
        best_d2 = d2;
        best_trig = t;
        break;
      }
    }
  }

  if (best_trig < camp->scripts.trigger_count &&
      rvn_script_vm_start(&camp->vm, &camp->scripts.triggers[best_trig]) == RVN_SCRIPT_OK) {
    g_render.script_active_trig = (uint32_t)best_trig;
    return 1;
  }
  return 0;
}

#endif /* RVN_SCRIPT_LIVE_INC_H */
