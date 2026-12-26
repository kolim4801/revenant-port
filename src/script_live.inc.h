/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_SCRIPT_LIVE_INC_H
#define RVN_SCRIPT_LIVE_INC_H


static void script_strip_quotes(const char *in, char *out, size_t cap)
{
  if (!cap) return;
  if (!in) { out[0] = '\0'; return; }
  while (*in == ' ' || *in == '\t') ++in;
  size_t n = strlen(in);
  while (n && (in[n - 1] == ' ' || in[n - 1] == '\t')) --n;
  if (n >= 2 && in[0] == '"' && in[n - 1] == '"') { ++in; n -= 2; }
  if (n >= cap) n = cap - 1;
  memmove(out, in, n);
  out[n] = '\0';
}

static int32_t script_clamp_i32(int64_t v)
{
  if (v < INT32_MIN) return INT32_MIN;
  if (v > INT32_MAX) return INT32_MAX;
  return (int32_t)v;
}

static void push_actor3d_slot(struct rvn_actor3d_slot *slot, const char *model_path,
                              int32_t x, int32_t y, int32_t z, uint8_t class_id,
                              int alive, float alpha, uint32_t *sprite_count);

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
        if (t && g_render.nav && g_render.nav->level == 47 &&
            ascii_ieq(name, "Andria3") && ascii_ieq(t->name, "Andria"))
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
  if (g_render.catalog) {
    for (uint32_t i = 0; i < g_render.world_ptr->entity_count; ++i) {
      const struct rvn_catalog_type *t =
          rvn_catalog_find_type(g_render.catalog, g_render.world_ptr->entities[i].type_id);
      if (t && ascii_ieq(t->name, name)) return (int32_t)i;
    }
  }
  return -1;
}

static uint32_t placement_idx_for_entity(int32_t widx)
{
  if (widx < 0 || (uint32_t)widx >= g_render.entity_state_count ||
      !g_render.entity_placement_idx || !g_render.placements)
    return UINT32_MAX;
  uint32_t pidx = g_render.entity_placement_idx[widx];
  return pidx < g_render.placement_count ? pidx : UINT32_MAX;
}

static int script_query_get_str(void *user, const char *actor, const char *prop,
                                char *buf, size_t cap)
{
  (void)user;
  int32_t idx = find_script_actor(actor);
  if (!prop || !buf || !cap || !ascii_ieq(prop, "LASTATTACK") || idx < 0 ||
      !g_render.combatants || (uint32_t)idx >= g_render.combatant_count) return 0;
  snprintf(buf, cap, "%s", g_render.combatants[idx].last_attack);
  return 1;
}

static int script_query_get_face(void *user, const char *actor, uint8_t *out_face_256)
{
  (void)user;
  if (!out_face_256) return 0;
  int32_t idx = find_script_actor(actor);
  if (idx >= 0 && g_render.combatants && (uint32_t)idx < g_render.combatant_count) {
    float yaw = idx == 0 ? g_render.hero_target_yaw[0] :
                g_render.npcs ? g_render.npcs[idx - 1].target_yaw :
                (float)g_render.combatants[idx].facing * (6.28318530717958647692f / 8.0f);
    *out_face_256 = retail_face_from_yaw(yaw);
    return 1;
  }
  int32_t widx = find_script_world_entity(actor);
  if (widx < 0) return 0;
  *out_face_256 = g_render.world_ptr->entities[widx].has_face_state ?
                  g_render.world_ptr->entities[widx].face : 0u;
  return 1;
}

static int script_query_get_stat(void *user, const char *actor, const char *stat_name,
                                 int32_t *out_val)
{
  const struct rvn_campaign *camp = user;
  if (!stat_name || !out_val)
    return 0;
  char clean[128];
  script_strip_quotes(stat_name, clean, sizeof clean);
  stat_name = clean;
  const int32_t idx = find_script_actor(actor);
  if (idx < 0) {
    const int32_t widx = find_script_world_entity(actor);
    if (widx >= 0 && (uint32_t)widx < g_render.entity_state_count) {
      if (ascii_ieq(stat_name, "STATE")) {
        *out_val = g_render.entity_script_state ? g_render.entity_script_state[widx] : 0;
        return 1;
      }
      if (ascii_ieq(stat_name, "LOCKED")) {
        *out_val = (g_render.entity_script_locked && g_render.entity_script_locked[widx] >= 0)
                       ? g_render.entity_script_locked[widx] : 0;
        return 1;
      }
    }
    return 0;
  }
  if (!g_render.combatants || (uint32_t)idx >= g_render.combatant_count)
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
    if (ascii_ieq(stat_name, "ATTACKLEVEL")) {
      *out_val = (int32_t)camp->attack_level;
      return 1;
    }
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
  if (find_script_actor(actor) != 0 && actor && *actor &&
      !ascii_ieq(actor, "player") && !ascii_ieq(actor, "locke")) return 0;
  char clean[128];
  script_strip_quotes(item_name, clean, sizeof clean);
  item_name = clean;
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
    if (ascii_contains(area_name, "dungeon")) {
      d = rvn_script_bank_find_doc(bank, "dungeon");
      if (d >= 0) return d;
    }
    if (ascii_contains(area_name, "ruins")) {
      d = rvn_script_bank_find_doc(bank, "ruins");
      if (d >= 0) return d;
    }
  }
  if (g_render.nav) {
    if (g_render.nav->level == 0) return rvn_script_bank_find_doc(bank, "forest");
    if (g_render.nav->level == 1) return rvn_script_bank_find_doc(bank, "town");
    if (g_render.nav->level == 2 || g_render.nav->level == 6) return rvn_script_bank_find_doc(bank, "keep");
    if (g_render.nav->level == 3) return rvn_script_bank_find_doc(bank, "tower");
    if (g_render.nav->level == 4) return rvn_script_bank_find_doc(bank, "arakna");
    if (g_render.nav->level == 5) return rvn_script_bank_find_doc(bank, "ruins");
    if (g_render.nav->level >= 30 && g_render.nav->level <= 39)
      return rvn_script_bank_find_doc(bank, "cave");
    if (g_render.nav->level >= 41 && g_render.nav->level <= 49)
      return rvn_script_bank_find_doc(bank, "dungeon");
    if (g_render.nav->level >= 50 && g_render.nav->level <= 58)
      return rvn_script_bank_find_doc(bank, "labyrinth");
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

static void script_shop_build_stock(const struct rvn_item_catalog *items);

static void script_apply_event(struct rvn_campaign *camp, uint32_t trig_idx,
                               const struct rvn_script_event *ev)
{
  if (!camp || !ev)
    return;
  const int32_t idx = find_script_actor(ev->actor);
  const int32_t widx = (idx < 0) ? find_script_world_entity(ev->actor) : -1;
  const uint32_t pidx = placement_idx_for_entity(widx);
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
    g_render.script_say_is_player = (idx == 0) ? 1u : 0u;
    g_render.script_say_fade = 1u;
    g_render.script_say_blocking = ev->nowait ? 0u : 1u;
    uint32_t voice_ticks = g_render.runtime ? rvn_app_runtime_play_speech_mp3(g_render.runtime, ev->text) : 0u;
    size_t slen = strlen(g_render.script_say_text);
    uint32_t dur = 50u + (uint32_t)(slen * 2u);
    if (dur < 70u) dur = 70u;
    if (dur > 180u) dur = 180u;
    if (voice_ticks > 0u) {
      uint32_t vdur = voice_ticks > 1790u ? 1800u : voice_ticks + 10u;
      if (vdur < 45u) vdur = 45u;
      if (vdur > 1800u) vdur = 1800u;
      g_render.script_say_ticks = vdur;
    } else {
      g_render.script_say_ticks = ev->nowait ? 60u : dur;
    }
    break;
  }

  case RVN_SCRIPT_EV_GOTO: {
    int32_t tx = ev->x, ty = ev->y;
    if ((ev->flags & RVN_SCRIPT_EVF_POLAR) != 0u) {
      int32_t rx, ry, rz;
      uint8_t face;
      if (!script_query_get_pos(camp, ev->key, &rx, &ry, &rz) ||
          !script_query_get_face(camp, ev->key, &face))
        break;
      int32_t dx, dy;
      rvn_script_polar_offset(face, ev->x, ev->y, &dx, &dy);
      tx = script_clamp_i32((int64_t)rx + dx);
      ty = script_clamp_i32((int64_t)ry + dy);
    } else if (ev->value == 1 && ev->key[0]) {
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
        } else
          break;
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
      }    } else if (ev->kind == RVN_SCRIPT_EV_MOVE && widx >= 0 && g_render.world_mut) {
      g_render.world_mut->entities[widx].x = script_clamp_i32((int64_t)g_render.world_mut->entities[widx].x + ev->x);
      g_render.world_mut->entities[widx].y = script_clamp_i32((int64_t)g_render.world_mut->entities[widx].y + ev->y);
      g_render.world_mut->entities[widx].z = script_clamp_i32((int64_t)g_render.world_mut->entities[widx].z + ev->z);
      if (pidx < g_render.placement_count) {
        g_render.placements[pidx].x = g_render.world_mut->entities[widx].x;
        g_render.placements[pidx].y = g_render.world_mut->entities[widx].y;
        g_render.placements[pidx].z = g_render.world_mut->entities[widx].z;
        expand_sector_cell_for_placement(pidx);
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
      yaw = yaw_from_retail_face((uint8_t)(ev->value & 255));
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
    } else if (pidx < g_render.placement_count) {
      g_render.placements[pidx].imagery = NULL;
      g_render.placements[pidx].bound = NULL;
    }
    break;

  case RVN_SCRIPT_EV_TOGGLE:
    if (ascii_ieq(ev->key, "PAUSE")) {
      rvn_campaign_set_trigger_paused(camp, trig_idx, ev->value < 0 ?
          !rvn_campaign_is_trigger_paused(camp, trig_idx) : ev->value != 0);
    } else if (ascii_ieq(ev->key, "AI") && npc && act) {
      int enabled = ev->value < 0 ? npc->script_ai_disabled : ev->value != 0;
      npc->script_ai_disabled = (uint8_t)!enabled;
      if (enabled) act->boss_flags &= ~RVN_CF_NOAI;
      else act->boss_flags |= RVN_CF_NOAI;
    } else if (ascii_ieq(ev->key, "INVISIBLE")) {
      if (npc) {
        npc->script_invisible = (ev->value < 0) ? (uint8_t)!npc->script_invisible : (uint8_t)(ev->value != 0);
      } else if (idx == 0) {
        g_render.script_hero_invisible = (ev->value >= 0) ? (uint8_t)(ev->value != 0) : 0u;
      } else if (pidx < g_render.placement_count) {
        int hide = ev->value < 0 ? g_render.placements[pidx].imagery != NULL : ev->value != 0;
        if (hide) {
          g_render.placements[pidx].imagery = NULL;
          g_render.placements[pidx].bound = NULL;
        } else if (g_render.entity_orig_imagery) {
          g_render.placements[pidx].imagery = g_render.entity_orig_imagery[widx];
          g_render.placements[pidx].bound = g_render.entity_orig_bound ? g_render.entity_orig_bound[widx] : NULL;
          expand_sector_cell_for_placement(pidx);
        }
      }
    } else if (ascii_ieq(ev->key, "NOWALK")) {
      if (ev->value == 0 && pidx < g_render.placement_count) {
        const struct rvn_catalog_type *t = g_render.catalog ? rvn_catalog_find_type(g_render.catalog, g_render.world_ptr->entities[widx].type_id) : NULL;
        const char *name = g_render.world_ptr->entities[widx].name;
        const char *type = t ? t->name : "";
        if (ascii_contains(name, "door") || ascii_contains(name, "gate") || ascii_contains(name, "wall") || ascii_contains(name, "barrier") || ascii_contains(type, "door") || ascii_contains(type, "gate") || ascii_contains(type, "wall") || ascii_contains(type, "barrier")) {
          g_render.placements[pidx].imagery = NULL;
          g_render.placements[pidx].bound = NULL;
        }
      }
    }
    break;

  case RVN_SCRIPT_EV_STAT: {
    char stat[128];
    script_strip_quotes(ev->key, stat, sizeof stat);
    if (idx == 0 && ascii_ieq(stat, "ATTACKLEVEL")) {
      camp->attack_level = ev->value > 0 ? (uint32_t)ev->value : 0u;
      (void)rvn_script_vm_set_var(&camp->vm, "__rvn_attack_level", ev->value > 0 ? ev->value : 0);
    } else if (idx == 0 && ascii_ieq(stat, "LEVEL")) {
      camp->sheet.level = (uint32_t)(ev->value < 1 ? 1 : ev->value > 99 ? 99 : ev->value);
    } else if (act && ascii_ieq(stat, "MANA")) {
      act->mana = ev->value;
    } else if (npc && ascii_ieq(stat, "AGGRESSIVE")) {
      npc->script_aggressive = (ev->value != 0) ? 1u : 0u;
      npc->script_passive = npc->script_aggressive ? 0u : 1u;
    } else if (widx >= 0 && ascii_ieq(ev->key, "LOCKED")) {
      if ((uint32_t)widx < g_render.entity_state_count && g_render.entity_script_locked)
        g_render.entity_script_locked[widx] = (ev->value != 0) ? 1 : 0;
      if (ev->value == 0 && pidx < g_render.placement_count) {
        const struct rvn_catalog_type *t = g_render.catalog
            ? rvn_catalog_find_type(g_render.catalog, g_render.world_ptr->entities[widx].type_id) : NULL;
        const char *name = g_render.world_ptr->entities[widx].name;
        const char *type = t ? t->name : "";
        if (ascii_contains(name, "door") || ascii_contains(name, "gate") ||
            ascii_contains(name, "wall") || ascii_contains(name, "port") ||
            ascii_contains(type, "door") || ascii_contains(type, "gate") ||
            ascii_contains(type, "wall") || ascii_contains(type, "port")) {
          g_render.placements[pidx].imagery = NULL;
          g_render.placements[pidx].bound = NULL;
        } else if (g_render.entity_orig_imagery && g_render.entity_orig_imagery[widx]) {
          g_render.placements[pidx].imagery = g_render.entity_orig_imagery[widx];
          g_render.placements[pidx].bound = g_render.entity_orig_bound ? g_render.entity_orig_bound[widx] : NULL;
          expand_sector_cell_for_placement(pidx);
        }
      }
    } else if (act && (ascii_ieq(ev->key, "HEALTH") || ascii_ieq(ev->key, "HP"))) {
      act->hp = ev->value;
    } else if (idx == 0 && ascii_ieq(ev->key, "XP")) {
      const int32_t target_xp = ev->value > 0 ? ev->value : 0;
      const int64_t cur_xp = (int64_t)camp->sheet.xp;
      if ((int64_t)target_xp > cur_xp) {
        const int64_t delta = (int64_t)target_xp - cur_xp;
        (void)rvn_char_sheet_add_xp(&camp->sheet, delta > INT32_MAX ? INT32_MAX : (int32_t)delta);
        if (act)
          rvn_char_sheet_apply_to_combatant(&camp->sheet, &camp->prog_rules,
                                           &camp->combat_rules, act);
      } else {
        camp->sheet.xp = target_xp;
      }
    }
    break;
  }

  case RVN_SCRIPT_EV_STATE: {
    char state[128];
    script_strip_quotes(ev->text, state, sizeof state);
    if (ascii_ieq(state, "pushlever") || ascii_ieq(state, "walkf")) {
      if (npc) { snprintf(npc->script_anim, sizeof npc->script_anim, "%.31s", state); npc->script_anim_ticks = 48u; }
      else if (idx == 0) { snprintf(g_render.script_hero_anim, sizeof g_render.script_hero_anim, "%.31s", state); g_render.script_hero_anim_ticks = 48u; }
    }
    if (widx >= 0 && (uint32_t)widx < g_render.entity_state_count) {
      int32_t old_state = g_render.entity_script_state ? g_render.entity_script_state[widx] : 0;
      if (ascii_contains(state, "opening") || ascii_ieq(state, "open")) {
        if (g_render.entity_script_state) g_render.entity_script_state[widx] = 1;
        if (pidx < g_render.placement_count) {
          g_render.placements[pidx].imagery = NULL;
          g_render.placements[pidx].bound = NULL;
        }
      } else if (ascii_contains(state, "closing") || ascii_ieq(state, "closed")) {
        if (g_render.entity_script_state) g_render.entity_script_state[widx] = 0;
        if (pidx < g_render.placement_count && g_render.entity_orig_imagery &&
            g_render.entity_orig_imagery[widx]) {
          g_render.placements[pidx].imagery = g_render.entity_orig_imagery[widx];
          g_render.placements[pidx].bound = g_render.entity_orig_bound ? g_render.entity_orig_bound[widx] : NULL;
          expand_sector_cell_for_placement(pidx);
        }
      } else {
        char *end;
        errno = 0;
        long parsed = strtol(state, &end, 10);
        if (errno != 0 || end == state || *end != '\0' || parsed < INT32_MIN || parsed > INT32_MAX)
          break;
        int32_t st = (int32_t)parsed;
        if (g_render.entity_script_state) g_render.entity_script_state[widx] = st;
        const char *orig = g_render.entity_orig_imagery ? g_render.entity_orig_imagery[widx] : NULL;
        if (pidx < g_render.placement_count &&
            (ascii_ieq(ev->actor, "ForBreakTable") || ascii_contains(orig ? orig : "", "BreakTable"))) {
          if (st == 1) {
            g_render.placements[pidx].imagery = "Imagery/Forest/BreakTable.I2D#1:0";
            g_render.placements[pidx].bound = &g_render.break_table_bound;
            expand_sector_cell_for_placement(pidx);
          } else if (st == 0 && orig) {
            g_render.placements[pidx].imagery = orig;
            g_render.placements[pidx].bound = g_render.entity_orig_bound ? g_render.entity_orig_bound[widx] : NULL;
            expand_sector_cell_for_placement(pidx);
          }
        }
      }
      if (g_render.runtime && g_render.entity_script_state &&
          g_render.entity_script_state[widx] != old_state && g_render.world_ptr) {
        const struct rvn_catalog_type *t = g_render.catalog
            ? rvn_catalog_find_type(g_render.catalog, g_render.world_ptr->entities[widx].type_id) : NULL;
        const char *name = g_render.world_ptr->entities[widx].name;
        const char *type = t ? t->name : "";
        if (ascii_contains(name, "lever") || ascii_contains(name, "door") ||
            ascii_contains(name, "gate") || ascii_contains(name, "switch") ||
            ascii_contains(name, "button") || ascii_contains(name, "chest") ||
            ascii_contains(type, "lever") || ascii_contains(type, "door") ||
            ascii_contains(type, "gate") || ascii_contains(type, "switch") ||
            ascii_contains(type, "button") || ascii_contains(type, "chest")) {
          int32_t new_state = g_render.entity_script_state[widx];
          rvn_app_runtime_play_effect_wav(g_render.runtime,
              new_state != 0 && new_state > old_state ? "leveropen" : "leverclose");
        }
      }
    }
    break;
  }

  case RVN_SCRIPT_EV_FIGHT:
    if (npc) {
      npc->script_aggressive = 1u;
      npc->script_passive = 0u;
      npc->forced_target_idx = find_script_actor(ev->text);
    }
    break;

  case RVN_SCRIPT_EV_INV: {
    if (ascii_ieq(ev->key, "GIVEWEAPONS")) {
      const int dst_is_player = ascii_contains(ev->text, "locke") || ascii_contains(ev->text, "player");
      /* LOCKE.GIVEWEAPONS "CHIEF2" transfers player weapons to an NPC; player.ADDINV handles Soul Cleaver below. */
      if (idx == 0 && ev->text[0] != '\0' && !dst_is_player &&
          g_render.combatants && !g_render.arena_weapons_stashed) {
        const struct rvn_inventory prev_inv = camp->inv;
        const uint16_t prev_mask = g_render.combatants[0].weapon_mask;
        const int32_t prev_damage = g_render.combatants[0].weapon_damage;
        g_render.arena_saved_weapon_mask = prev_mask;
        g_render.arena_saved_weapon_damage = prev_damage;
        g_render.arena_weapons_stashed = 1u;
        g_render.arena_stashed_count = 0u;
        for (uint8_t slot = 0; slot < RVN_EQ_SLOTS &&
             g_render.arena_stashed_count < sizeof g_render.arena_stashed_slots; ++slot) {
          const struct rvn_item_stack item = camp->inv.equipped[slot];
          if (!camp->inv.equipped_valid[slot] || !item.count ||
              !arena_weapon(rvn_item_catalog_find_type(&camp->items, item.type_id))) continue;
          const uint8_t k = g_render.arena_stashed_count++;
          g_render.arena_stashed_items[k] = item;
          g_render.arena_stashed_slots[k] = slot;
          camp->inv.equipped_valid[slot] = false;
          camp->inv.equipped[slot] = (struct rvn_item_stack){0};
        }
        struct rvn_combatant disarmed = g_render.combatants[0];
        rvn_inv_sync_equipment(&camp->inv, &camp->items, &disarmed);
        if (g_render.arena_stashed_count)
          g_render.arena_saved_weapon_damage = disarmed.weapon_damage -
              camp->inv.applied_weapon_damage;
        if (persist_arena_stash_to_vm(camp) != 0) {
          camp->inv = prev_inv;
          clear_arena_stash_runtime();
          rvn_log(RVN_LOG_WARN, "arena", "could not persist stashed weapons");
          break;
        }
        disarmed.weapon_mask = RVN_WM_HAND;
        disarmed.weapon_damage = 12;
        g_render.combatants[0] = disarmed;
        sync_hero_gear_visuals();
      } else if (dst_is_player && g_render.combatants && g_render.arena_weapons_stashed) {
        restore_arena_weapons();
      }
      break;
    }
    if (idx != 0) break;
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
                 "Received %.80s", p);
        g_render.runtime->toast_ticks = 180u;
      }
    }
    break;
  }

  case RVN_SCRIPT_EV_ADD: {
    if (ev->value < 0) break;
    const int special_vfx = ascii_contains(ev->text, "gvortex") || ascii_contains(ev->text, "irisflare");
    const int32_t def_x = g_render.nav ? g_render.nav->walker.x : (special_vfx ? 1207 : 0);
    const int32_t def_y = g_render.nav ? g_render.nav->walker.y : (special_vfx ? 547 : 0);
    const int32_t def_z = g_render.nav ? g_render.nav->walker.z : (special_vfx ? 17 : 0);
    const int32_t spawn_x = ev->value == 0 ? def_x : ev->x;
    const int32_t spawn_y = ev->value == 0 ? def_y : ev->y;
    int32_t spawn_z;
    if (ev->value == 0) spawn_z = def_z;
    else if ((ev->flags & RVN_SCRIPT_EVF_2D) != 0u) {
      int16_t gz = g_render.walkmap ? rvn_walkmap_sample(g_render.walkmap, spawn_x, spawn_y) : RVN_WALK_VOID;
      spawn_z = (gz != RVN_WALK_VOID && gz != RVN_WALK_BLOCKED) ? gz : def_z;
    } else spawn_z = ev->z;
    if (g_render.vfx && special_vfx) {
      const int is_iris = ascii_contains(ev->text, "irisflare");
      struct rvn_vfx_spawn_params vp = {
        .kind = RVN_VFX_NORMAL,
        .x = spawn_x, .y = spawn_y, .z = spawn_z,
        .yaw_rad = 0.0f,
        .scale_mul = is_iris ? 1.0f : 0.72f,
        .frame_rate = is_iris ? 1.0f : 2.0f,
        .max_ticks = is_iris ? 72u : 0u,
        .has_light = 1u,
        .force_no_ztest = 1u,
        .light_r = is_iris ? 120u : 44u,
        .light_g = is_iris ? 200u : 212u,
        .light_b = is_iris ? 255u : 76u,
        .light_intensity = is_iris ? 180u : 85u,
        .light_radius = is_iris ? 240u : 160u,
        .light_mult = is_iris ? 20u : 12u
      };
      snprintf(vp.model_path, sizeof vp.model_path, "%s",
               is_iris ? "Imagery/Misc/irisflare.i3d" : "Imagery/Magic/gvortex.I3D");
      snprintf(vp.state_name, sizeof vp.state_name, "%s", is_iris ? "STILL" : "start");
      snprintf(vp.tag, sizeof vp.tag, "%s", is_iris ? "irisflare" : "gvortex");
      (void)rvn_vfx_spawn(g_render.vfx, &vp);
    } else if (ev->text[0]) {
      char vpath[128];
      enum rvn_spell_vfx_mode vmode = RVN_SPELL_VFX_NORMAL;
      const char *model = NULL;
      if (g_render.vfx && rvn_spell_resolve_vfx(NULL, NULL, ev->text, vpath, sizeof vpath, &vmode) == 0 &&
          (!ascii_ieq(vpath, "Imagery/Magic/fireflash.i3d") ||
           ascii_ieq(ev->text, "fireflash") ||
           ascii_ieq(ev->text, "priest fire flash")) &&
          rvn_vfx_has_model(g_render.vfx, vpath))
        model = vpath;
      else if (g_render.vfx && rvn_vfx_has_model(g_render.vfx, ev->text))
        model = ev->text;
      else if (g_render.vfx && g_render.catalog) {
        for (size_t i = 0; i < g_render.catalog->type_count; ++i) {
          const struct rvn_catalog_type *t = &g_render.catalog->types[i];
          if (ascii_ieq(t->class_name, "EFFECT") && ascii_ieq(t->name, ev->text) &&
              rvn_vfx_has_model(g_render.vfx, t->imagery)) {
            model = t->imagery;
            break;
          }
        }
      }
      struct rvn_vfx_spawn_params vp = {
        .x = spawn_x, .y = spawn_y, .z = spawn_z,
        .scale_mul = 1.0f, .frame_rate = 1.0f, .max_ticks = 90u
      };
      if (model) {
        snprintf(vp.model_path, sizeof vp.model_path, "%.127s", model);
        (void)rvn_vfx_spawn(g_render.vfx, &vp);
      } else {
        char clean[128];
        const char *matched_name = NULL;
        script_strip_quotes(ev->text, clean, sizeof clean);
        const struct rvn_char_def *cd = rvn_char_catalog_find(&g_render.char_catalog, clean);
        if (cd) matched_name = cd->name;
        else if (g_render.catalog) {
          for (size_t i = 0; i < g_render.catalog->type_count; ++i) {
            const struct rvn_catalog_type *t = &g_render.catalog->types[i];
            if (ascii_ieq(t->class_name, "CHARACTER") &&
                (ascii_ieq(t->name, clean) || ascii_contains(t->imagery, clean))) {
              cd = rvn_char_catalog_find(&g_render.char_catalog, t->name);
              matched_name = cd ? cd->name : t->name;
              break;
            }
          }
        }
        if (matched_name && has_dynamic_summon_slot())
          (void)spawn_dynamic_summon(matched_name, spawn_x, spawn_y, spawn_z, 0, -1);
      }
    }
    break;
  }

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
    else if (npc) npc->in_combat_stance = (uint8_t)(ev->value != 0);
    break;

  case RVN_SCRIPT_EV_PLAY:
    if (g_render.runtime && ev->key[0]) {
      char clean[128];
      script_strip_quotes(ev->key, clean, sizeof clean);
      if (clean[0])
        rvn_app_runtime_play_effect_wav(g_render.runtime, clean);
    }
    break;

  case RVN_SCRIPT_EV_MESSAGE:
    if (g_render.runtime) {
      char clean[256];
      script_strip_quotes(ev->text, clean, sizeof clean);
      const char *msg = rvn_campaign_dialog_text(camp, clean);
      snprintf(g_render.runtime->toast, sizeof g_render.runtime->toast, "%.95s", msg && *msg ? msg : clean);
      g_render.runtime->toast_ticks = 180u;
    }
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
    } else if (ascii_ieq(ev->key, "SPECIFICATTACK")) {
      char clean[128];
      script_strip_quotes(ev->text, clean, sizeof clean);
      if (act) (void)rvn_combat_start_named_attack(act, &g_render.char_catalog, clean);
      if (npc) { snprintf(npc->script_anim, sizeof npc->script_anim, "%.31s", clean); npc->script_anim_ticks = 32u; }
    } else if (ascii_ieq(ev->key, "OPERATE")) {
      if (widx >= 0 && (uint32_t)widx < g_render.entity_state_count && g_render.entity_script_state) {
        g_render.entity_script_state[widx] ^= 1;
        const struct rvn_catalog_type *type = g_render.world_ptr && g_render.catalog &&
            (uint32_t)widx < g_render.world_ptr->entity_count ?
            rvn_catalog_find_type(g_render.catalog, g_render.world_ptr->entities[widx].type_id) : NULL;
        const char *name = type ? type->name : "";
        const char *cls = type ? type->class_name : "";
        if (pidx < g_render.placement_count &&
            (ascii_contains(name, "door") || ascii_contains(name, "gate") ||
             ascii_contains(name, "wall") || ascii_contains(name, "port") ||
             ascii_contains(cls, "door") || ascii_contains(cls, "gate") ||
             ascii_contains(cls, "wall") || ascii_contains(cls, "port"))) {
          if (g_render.entity_script_state[widx]) {
            g_render.placements[pidx].imagery = NULL;
            g_render.placements[pidx].bound = NULL;
          } else if (g_render.entity_orig_imagery) {
            g_render.placements[pidx].imagery = g_render.entity_orig_imagery[widx];
            g_render.placements[pidx].bound = g_render.entity_orig_bound ? g_render.entity_orig_bound[widx] : NULL;
            expand_sector_cell_for_placement(pidx);
          }
        }
      }
    } else if (ascii_ieq(ev->key, "SETFROMEXIT")) {
      rvn_script_vm_set_var(&camp->vm, "TOWNTELACTIVESTATE", 1);
      if (widx >= 0) { g_render.script_last_activate_entity = widx; g_render.script_last_activate_valid = 1u; }
    } else if (ascii_ieq(ev->key, "GIVE")) {
      const char *p = ev->text;
      while (*p == ' ' || *p == '\t') ++p;
      while (*p && *p != ' ' && *p != '\t') ++p;
      char clean[128];
      script_strip_quotes(p, clean, sizeof clean);
      const struct rvn_item_def *it = rvn_item_catalog_find_name(&camp->items, clean);
      if (it && rvn_inv_add(&camp->inv, &camp->items, it->type_id, 1u) == 0 && g_render.runtime) {
        snprintf(g_render.runtime->toast, sizeof g_render.runtime->toast, "Received %.80s", clean);
        g_render.runtime->toast_ticks = 180u;
      }
    } else if (ascii_ieq(ev->key, "EQUIP") || ascii_ieq(ev->key, "UNEQUIP")) {
      if (idx != 0 || !act) break;
      char clean[128]; uint32_t mask = 0u; int damage = 0;
      script_strip_quotes(ev->text, clean, sizeof clean);
      const int equip = ascii_ieq(ev->key, "EQUIP");
      const size_t count = equip ? camp->inv.bag_count : RVN_EQ_SLOTS;
      const struct rvn_item_stack *stacks = equip ? camp->inv.bag : camp->inv.equipped;
      size_t i;
      for (i = 0; i < count; ++i) {
        if ((!equip && !camp->inv.equipped_valid[i]) || !stacks[i].count) continue;
        const struct rvn_item_def *def = rvn_item_catalog_find_type(&camp->items, stacks[i].type_id);
        if (!def || !ascii_ieq(clean, def->name)) continue;
        if (equip && g_render.arena_weapons_stashed == 1u && arena_weapon(def)) break;
        int rc;
        if (equip) {
          const struct rvn_class_rules *cls = rvn_prog_find_class(&camp->prog_rules, camp->sheet.class_name);
          rc = rvn_inv_equip(&camp->inv, &camp->items, def->type_id, &camp->sheet, cls, act);
        } else {
          rc = rvn_inv_unequip(&camp->inv, &camp->items, (uint8_t)i, act);
        }
        if (rc == 0) sync_hero_gear_visuals();
        break;
      }
      if (i < count) break;
      if (ascii_contains(clean, "sword")) { mask = RVN_WM_SWORD; damage = 24; }
      else if (ascii_contains(clean, "dagger") || ascii_contains(clean, "knife") || ascii_contains(clean, "knives")) { mask = RVN_WM_KNIFE; damage = 16; }
      else if (ascii_contains(clean, "axe")) { mask = RVN_WM_AXE; damage = 24; }
      else if (ascii_contains(clean, "staff") || ascii_contains(clean, "stave")) { mask = RVN_WM_STAFF; damage = 20; }
      else if (ascii_contains(clean, "bludgeon") || ascii_contains(clean, "mace") || ascii_contains(clean, "club") || ascii_contains(clean, "hammer")) { mask = RVN_WM_BLUDGEON; damage = 20; }
      else if (ascii_contains(clean, "crossbow")) { mask = RVN_WM_CROSSBOW; damage = 20; }
      else if (ascii_contains(clean, "bow")) { mask = RVN_WM_BOW; damage = 20; }
      if (mask) {
        if (equip) {
          if (g_render.arena_weapons_stashed == 1u) break;
          act->weapon_mask |= mask;
          if (act->weapon_damage < damage) act->weapon_damage = damage;
        } else {
          act->weapon_mask &= ~mask;
          if (!(act->weapon_mask & (RVN_WM_SWORD | RVN_WM_KNIFE | RVN_WM_AXE | RVN_WM_STAFF | RVN_WM_BLUDGEON)))
            act->weapon_mask |= RVN_WM_HAND;
        }
      }
    } else if (ascii_ieq(ev->key, "INCIDENTALS")) {
      if (npc) npc->incidentals_off = (ascii_ieq(ev->text, "off") || ascii_ieq(ev->text, "0")) ? 1u : 0u;
    } else if (ascii_ieq(ev->key, "BUYSELLINIT")) {
      memset(&g_render.shop, 0, sizeof g_render.shop);
    } else if (ascii_ieq(ev->key, "BUYSELLSALESPERSON")) {
      script_strip_quotes(ev->text, g_render.shop.salesperson, sizeof g_render.shop.salesperson);
    } else if (ascii_ieq(ev->key, "BUYSELLSHOPTYPE")) {
      script_strip_quotes(ev->text, g_render.shop.shop_type, sizeof g_render.shop.shop_type);
    } else if (ascii_ieq(ev->key, "BUYSELLPURCHASEDIALOG")) {
      script_strip_quotes(ev->text, g_render.shop.purchase_dlg, sizeof g_render.shop.purchase_dlg);
    } else if (ascii_ieq(ev->key, "BUYSELLNOGOLDDIALOG")) {
      script_strip_quotes(ev->text, g_render.shop.nogold_dlg, sizeof g_render.shop.nogold_dlg);
    } else if (ascii_ieq(ev->key, "BUYSELLADD") || ascii_ieq(ev->key, "BUYSELLADDBUYITEM")) {
      char name[64]; const char *p = ev->text; size_t n = 0;
      while (*p == ' ' || *p == '\t') ++p;
      if (*p == '"') {
        ++p; while (*p && *p != '"') { if (n + 1u < sizeof name) name[n++] = *p; ++p; }
        if (*p == '"') ++p;
      } else {
        while (*p && *p != ' ' && *p != '\t') { if (n + 1u < sizeof name) name[n++] = *p; ++p; }
      }
      name[n] = '\0';
      if (n && ascii_ieq(ev->key, "BUYSELLADD") && g_render.shop.explicit_sell_count < RVN_INV_CAP) {
        char *end; unsigned long price = strtoul(p, &end, 10);
        const struct rvn_item_def *it = rvn_item_catalog_find_name(&camp->items, name);
        if (end == p || price == 0u) price = it && it->value > 0 ? (uint32_t)it->value : 50u;
        if (price > UINT32_MAX) price = UINT32_MAX;
        uint32_t i = g_render.shop.explicit_sell_count++;
        g_render.shop.sell_count = g_render.shop.explicit_sell_count;
        snprintf(g_render.shop.sell_names[i], sizeof g_render.shop.sell_names[i], "%s", name);
        g_render.shop.sell_prices[i] = (uint32_t)price;
      } else if (n && ascii_ieq(ev->key, "BUYSELLADDBUYITEM") && g_render.shop.buy_count < 32u) {
        uint32_t i = g_render.shop.buy_count++;
        snprintf(g_render.shop.buy_names[i], sizeof g_render.shop.buy_names[i], "%s", name);
      }
    } else if (ascii_ieq(ev->key, "BUYSELLADDBUYITEMS")) {
      g_render.shop.buy_all_class = 1u;
    } else if (ascii_ieq(ev->key, "BUYSELLADDBUYCRITERIA") ||
               ascii_ieq(ev->key, "BUYSELLREMOVEBUYCRITERIA") ||
               ascii_ieq(ev->key, "BUYSELLADDCRITERIA") ||
               ascii_ieq(ev->key, "BUYSELLREMOVECRITERIA")) {
      char field[64]; const char *p = ev->text; size_t n = 0;
      while (*p == ' ' || *p == '\t') ++p;
      const int quoted = *p == '"';
      if (quoted) ++p;
      while (*p && (quoted ? *p != '"' : *p != ' ' && *p != '\t')) {
        if (n + 1u < sizeof field) field[n++] = *p;
        ++p;
      }
      if (quoted && *p == '"') ++p;
      field[n] = '\0';
      int lo, hi;
      const int sell_add = ascii_ieq(ev->key, "BUYSELLADDCRITERIA");
      const int sell_remove = ascii_ieq(ev->key, "BUYSELLREMOVECRITERIA");
      if (sell_add && ascii_ieq(field, "minstrength") && sscanf(p, "%d", &lo) == 1) {
        g_render.shop.sell_minstr_filter = lo;
        g_render.shop.sell_criteria_active = 1u;
      } else if (!sell_add && ascii_ieq(field, "EQSLOT") && sscanf(p, "%d %d", &lo, &hi) == 2) {
        if (lo < 0) lo = 0; else if (lo > 31) lo = 31;
        if (hi < 0) hi = 0; else if (hi > 31) hi = 31;
        uint32_t *mask = ascii_ieq(ev->key, "BUYSELLADDBUYCRITERIA") ?
            &g_render.shop.buy_eqslot_allow_mask : &g_render.shop.buy_eqslot_deny_mask;
        if (sell_remove) {
          mask = &g_render.shop.sell_eqslot_deny_mask;
          g_render.shop.sell_criteria_active = 1u;
        }
        for (int slot = lo; slot <= hi; ++slot) *mask |= 1u << slot;
      }
    } else if (ascii_ieq(ev->key, "BUYSELLSCREEN")) {
      clear_mouse_steer();
      memset(g_render.hero_move_hold, 0, sizeof g_render.hero_move_hold);
      g_render.shop.mode = ascii_contains(g_render.shop.shop_type, "sell") ? 1u : 0u;
      if (g_render.shop.sell_criteria_active && !g_render.shop.mode)
        script_shop_build_stock(&camp->items);
      g_render.shop.active = 1u;
      g_render.shop.focus = 0;
      g_render.shop.scroll = 0u;
    } else if (ascii_ieq(ev->key, "PLAYERLEVEL")) {
      if (idx == 0) {
        int lv = atoi(ev->text);
        if (lv < 1) lv = 1;
        if (lv > 99) lv = 99;
        camp->sheet.level = lv;
        camp->sheet.next_level_xp = (int32_t)((int64_t)lv * (lv + 1) * 500);
        if (act)
          rvn_char_sheet_apply_to_combatant(&camp->sheet, &camp->prog_rules,
                                           &camp->combat_rules, act);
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
        char clean[128];
        script_strip_quotes(ev->text, clean, sizeof clean);
        script_get_item(camp, clean);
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
  int master_doc = rvn_script_bank_find_doc(&camp->scripts, "master");
  g_render.script_doc_idx = doc;
  rvn_campaign_sync_always_doc_filtered(camp, doc, script_always_owner_on_level, NULL);

  if (g_render.script_hero_anim_ticks > 0u)
    g_render.script_hero_anim_ticks--;
  if (g_render.script_advance_req) {
    g_render.script_advance_req = 0u;
    g_render.script_say_ticks = 0u;
    g_render.script_say_blocking = 0u;
    rvn_app_runtime_stop_speech(rt);
  } else if (g_render.script_say_ticks > 0u) {
    g_render.script_say_ticks--;
    if (g_render.script_say_ticks == 0u)
      g_render.script_say_blocking = 0u;
  }
  if (g_render.script_say_ticks > 0u ||
      (camp->vm.state == RVN_SCRIPT_VM_WAIT_RESPONSE && camp->vm.choice_count > 0u)) {
    if (g_render.script_say_fade < 12u) ++g_render.script_say_fade;
  } else {
    g_render.script_say_fade = 0u;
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
    if ((llabs(dx) <= 32 && llabs(dy) <= 32 && dx * dx + dy * dy <= 32 * 32) || g_render.script_walk_timeout == 0u ||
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
      if (g_render.combatants[i].hp <= 0 || npc->script_deleted) {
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
    .get_actor_pos = script_query_get_pos,
    .get_actor_str = script_query_get_str,
    .get_actor_face = script_query_get_face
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

  while (!g_render.shop.active && g_render.script_ev_head != g_render.script_ev_tail) {
    if ((g_render.script_say_ticks > 0u && g_render.script_say_blocking) ||
        g_render.script_hero_walk || npc_walking)
      break;
    const struct rvn_script_event ev = g_render.script_ev_q[g_render.script_ev_head];
    const uint32_t tidx = g_render.script_ev_trig[g_render.script_ev_head];
    g_render.script_ev_head = (g_render.script_ev_head + 1u) % RVN_SCRIPT_MAX_EVENTS;
    script_apply_event(camp, tidx, &ev);
    if (g_render.shop.active) break;
    if (!ev.nowait && (ev.kind == RVN_SCRIPT_EV_SAY || ev.kind == RVN_SCRIPT_EV_GOTO))
      break;
  }

  if (camp->vm.state == RVN_SCRIPT_VM_WAIT_BUYSELL || g_render.shop.active)
    return;

  if (g_render.script_doc_idx < 0) {
    doc = script_resolve_current_doc(camp);
    g_render.script_doc_idx = doc;
    rvn_campaign_sync_always_doc_filtered(camp, doc, script_always_owner_on_level, NULL);
  }

  if ((g_render.script_say_ticks > 0u && g_render.script_say_blocking) ||
      g_render.script_hero_walk || npc_walking ||
      g_render.script_ev_head != g_render.script_ev_tail)
    return;

  if (camp->vm.state == RVN_SCRIPT_VM_IDLE || camp->vm.state == RVN_SCRIPT_VM_DONE) {
    if (!g_render.script_control_locked && g_render.world_ptr) {
      int32_t last = g_render.script_last_activate_entity;
      if (g_render.script_last_activate_valid) {
        if (last < 0 || (uint32_t)last >= g_render.world_ptr->entity_count)
          g_render.script_last_activate_valid = 0u;
        else {
          int64_t dx = (int64_t)g_render.world_ptr->entities[last].x - g_render.nav->walker.x;
          int64_t dy = (int64_t)g_render.world_ptr->entities[last].y - g_render.nav->walker.y;
          if (llabs(dx) > 72 || llabs(dy) > 72 || dx * dx + dy * dy > 72 * 72) g_render.script_last_activate_valid = 0u;
        }
      }
      if (!g_render.script_last_activate_valid) {
        for (uint32_t ei = 0; ei < g_render.world_ptr->entity_count && !g_render.script_last_activate_valid; ++ei) {
          const struct rvn_world_entity *ent = &g_render.world_ptr->entities[ei];
          int64_t dx = (int64_t)ent->x - g_render.nav->walker.x;
          int64_t dy = (int64_t)ent->y - g_render.nav->walker.y;
          int64_t dz = (int64_t)ent->z - g_render.nav->walker.z;
          if (!ent->name[0] || llabs(dx) > 44 || llabs(dy) > 44 || llabs(dz) > 64 || dx * dx + dy * dy > 44 * 44) continue;
          for (size_t t = 0; t < camp->scripts.trigger_count; ++t) {
            const struct rvn_script_trigger *tr = &camp->scripts.triggers[t];
            if ((doc < 0 || tr->doc_index != (uint32_t)doc) &&
                (master_doc < 0 || tr->doc_index != (uint32_t)master_doc)) continue;
            if (tr->kind != RVN_SCRIPT_TRIG_ACTIVATE || rvn_campaign_is_trigger_paused(camp, t) ||
                (!ascii_ieq(tr->owner, ent->name) && !ascii_ieq(tr->subject, ent->name))) continue;
            if (rvn_script_vm_start(&camp->vm, tr) == RVN_SCRIPT_OK) {
              g_render.script_active_trig = (uint32_t)t;
              g_render.script_last_activate_entity = (int32_t)ei;
              g_render.script_last_activate_valid = 1u;
            }
            break;
          }
        }
      }
    }
    if ((camp->vm.state == RVN_SCRIPT_VM_IDLE || camp->vm.state == RVN_SCRIPT_VM_DONE) && (doc >= 0 || master_doc >= 0)) {
      static const int32_t z_probes[] = {0, -4, 4, -8, 8, -12, 12, -16, 16};
      size_t found = 0;
      const struct rvn_script_trigger *trig = NULL;
      for (int di = 0; di < 2 && !trig; ++di) {
       int search_doc = di == 0 ? doc : master_doc;
       if (search_doc < 0 || (di == 1 && search_doc == doc)) continue;
       for (size_t zp = 0; zp < sizeof z_probes / sizeof z_probes[0] && !trig; ++zp) {
        size_t search_from = 0;
        while ((trig = rvn_script_bank_find_cube_doc(
                    &camp->scripts, search_doc, "player", g_render.nav->walker.x,
                    g_render.nav->walker.y, g_render.nav->walker.z + z_probes[zp],
                    search_from, &found)) != NULL) {
          if (!rvn_campaign_is_trigger_paused(camp, found)) break;
          search_from = found + 1u;
        }
      }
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

static int script_shop_matches_type(const struct rvn_item_def *it)
{
  if (ascii_contains(g_render.shop.shop_type, "weapon")) return arena_weapon(it);
  if (ascii_contains(g_render.shop.shop_type, "armor")) return it->item_class == RVN_ITEM_ARMOR;
  return it->item_class == RVN_ITEM_POTION || it->item_class == RVN_ITEM_FOOD ||
      it->item_class == RVN_ITEM_INVCONTAINER || it->item_class == RVN_ITEM_LIGHTSOURCE ||
      it->item_class == RVN_ITEM_TOOL;
}

static void script_shop_build_stock(const struct rvn_item_catalog *items)
{
  const uint32_t first = g_render.shop.explicit_sell_count;
  uint32_t count = first;
  for (size_t i = 0; i < items->count; ++i) {
    const struct rvn_item_def *it = &items->items[i];
    if (it->value <= 0 || it->min_strength < g_render.shop.sell_minstr_filter ||
        !script_shop_matches_type(it)) continue;
    if (it->eq_slot >= 0 && it->eq_slot < 32 &&
        (g_render.shop.sell_eqslot_deny_mask & (1u << it->eq_slot))) continue;
    uint32_t j = 0;
    while (j < first && !ascii_ieq(g_render.shop.sell_names[j], it->name)) ++j;
    if (j < first) continue;

    const uint32_t price = (uint32_t)it->value;
    while (j < count && g_render.shop.sell_prices[j] <= price) ++j;
    if (j == RVN_INV_CAP) continue;
    if (count < RVN_INV_CAP) ++count;
    memmove(g_render.shop.sell_names + j + 1, g_render.shop.sell_names + j,
            (count - j - 1) * sizeof g_render.shop.sell_names[0]);
    memmove(g_render.shop.sell_prices + j + 1, g_render.shop.sell_prices + j,
            (count - j - 1) * sizeof g_render.shop.sell_prices[0]);
    snprintf(g_render.shop.sell_names[j], sizeof g_render.shop.sell_names[j], "%s", it->name);
    g_render.shop.sell_prices[j] = price;
  }
  g_render.shop.sell_count = count;
}

static int script_shop_can_buy_item(const struct rvn_item_def *it)
{
  if (!it || it->value <= 0 || it->item_class == RVN_ITEM_KEY || it->item_class == RVN_ITEM_MONEY ||
      it->item_class == RVN_ITEM_SCROLL || it->item_class == RVN_ITEM_TALISMAN) return 0;
  for (uint32_t i = 0; i < g_render.shop.buy_count; ++i)
    if (ascii_ieq(it->name, g_render.shop.buy_names[i])) return 1;
  const int valid_slot = it->eq_slot >= 0 && it->eq_slot < 32;
  const int denied = valid_slot && (g_render.shop.buy_eqslot_deny_mask & (1u << it->eq_slot)) != 0u;
  if (!denied && valid_slot && (g_render.shop.buy_eqslot_allow_mask & (1u << it->eq_slot)) != 0u) return 1;
  return !denied && g_render.shop.buy_all_class && script_shop_matches_type(it);
}

static size_t script_shop_sellable_bag_indices(const struct rvn_campaign *camp, size_t *out, size_t cap)
{
  size_t count = 0;
  for (size_t bi = 0; bi < camp->inv.bag_count; ++bi) {
    if (!script_shop_can_buy_item(rvn_item_catalog_find_type(&camp->items, camp->inv.bag[bi].type_id))) continue;
    if (out && count < cap) out[count] = bi;
    ++count;
  }
  return count;
}

static int script_mouse_to_fb(int win_x, int win_y, int32_t *out_x, int32_t *out_y)
{
  int win_w = 0, win_h = 0;
  if (!g_render.fb.w || !g_render.fb.h) return 0;
  SDL_GetWindowSize(rvn_platform_window(), &win_w, &win_h);
  if (win_w <= 0 || win_h <= 0) return 0;
  int w = win_w;
  int h = (int)((int64_t)win_w * g_render.fb.h / g_render.fb.w);
  if (h > win_h) {
    h = win_h;
    w = (int)((int64_t)win_h * g_render.fb.w / g_render.fb.h);
  }
  if (w <= 0 || h <= 0) return 0;
  int x = win_x - (win_w - w) / 2;
  int y = win_y - (win_h - h) / 2;
  if (x < 0 || x >= w || y < 0 || y >= h) return 0;
  *out_x = (int32_t)((int64_t)x * g_render.fb.w / w);
  *out_y = (int32_t)((int64_t)y * g_render.fb.h / h);
  return 1;
}

static void script_build_hud_dialogue(const struct rvn_campaign *camp, int wait_choice,
                                      struct rvn_hud_dialogue *dlg)
{
  *dlg = (struct rvn_hud_dialogue){0};
  dlg->speaker_name = g_render.script_speaker[0] ? g_render.script_speaker : NULL;
  dlg->speaker_model_path = g_render.script_speaker_model[0] ? g_render.script_speaker_model : NULL;
  dlg->text = g_render.script_say_text[0] ? g_render.script_say_text : NULL;
  dlg->is_player_line = g_render.script_say_is_player;
  dlg->fade_alpha = (uint8_t)(g_render.script_say_fade >= 12u || g_render.script_say_fade == 0u ? 255u : (g_render.script_say_fade * 255u) / 12u);
  if (wait_choice) {
    uint32_t n = camp->vm.choice_count > 8u ? 8u : camp->vm.choice_count;
    dlg->choice_count = n;
    dlg->choice_focus = g_render.script_choice_focus;
    for (uint32_t i = 0; i < n; ++i) {
      const char *ct = rvn_campaign_dialog_text(camp, camp->vm.choices[i].cue);
      dlg->choices[i] = (ct && *ct) ? ct : camp->vm.choices[i].cue;
    }
  }
}

static uint32_t script_shop_sell_price(const struct rvn_item_def *it)
{
  if (!it || it->value <= 0) return 0u;
  uint32_t base_price = (uint32_t)it->value;
  for (uint32_t si = 0; si < g_render.shop.sell_count; ++si) {
    if (ascii_ieq(g_render.shop.sell_names[si], it->name) &&
        g_render.shop.sell_prices[si] < base_price)
      base_price = g_render.shop.sell_prices[si];
  }
  return base_price / 2u;
}

static void script_build_hud_shop(const struct rvn_campaign *camp, struct rvn_hud_shop *shop,
                                  char labels[RVN_INV_CAP][96], const char *ptrs[RVN_INV_CAP],
                                  size_t sellable[RVN_INV_CAP], size_t *out_sellable_count)
{
  size_t count = script_shop_sellable_bag_indices(camp, sellable, RVN_INV_CAP);
  *out_sellable_count = count;
  size_t n = g_render.shop.mode ? count : g_render.shop.sell_count;
  if (n > RVN_INV_CAP) n = RVN_INV_CAP;
  for (size_t i = 0; i < n; ++i) {
    if (g_render.shop.mode) {
      const struct rvn_item_stack *stack = &camp->inv.bag[sellable[i]];
      const struct rvn_item_def *it = rvn_item_catalog_find_type(&camp->items, stack->type_id);
      snprintf(labels[i], 96, "%.50s x%u  %u gold", it ? it->name : "Unknown item",
               stack->count, script_shop_sell_price(it));
    } else {
      snprintf(labels[i], 96, "%.63s  %u gold", g_render.shop.sell_names[i], g_render.shop.sell_prices[i]);
    }
    ptrs[i] = labels[i];
  }
  *shop = (struct rvn_hud_shop){g_render.shop.salesperson, g_render.shop.shop_type,
      g_render.shop.mode, camp->inv.gold, g_render.shop.focus, g_render.shop.scroll, (uint32_t)n, ptrs};
}

static void script_shop_sync_scroll(size_t count)
{
  uint32_t max_scroll = count > 10u ? (uint32_t)(count - 10u) : 0u;
  if (g_render.shop.scroll > max_scroll) g_render.shop.scroll = max_scroll;
  if (g_render.shop.focus >= 0) {
    uint32_t focus = (uint32_t)g_render.shop.focus;
    if (focus < g_render.shop.scroll) g_render.shop.scroll = focus;
    else if (focus >= g_render.shop.scroll + 10u) g_render.shop.scroll = focus - 9u;
  }
}

static void script_shop_activate_focus(struct rvn_campaign *camp, const size_t *sellable,
                                       size_t sellable_count)
{
  struct rvn_app_runtime *rt = g_render.runtime;
  size_t count = g_render.shop.mode ? sellable_count : g_render.shop.sell_count;
  if (g_render.shop.focus < 0 || (size_t)g_render.shop.focus >= count) return;
      const size_t i = (size_t)g_render.shop.focus;
      if (!g_render.shop.mode) {
        const char *name = g_render.shop.sell_names[i];
        const uint32_t price = g_render.shop.sell_prices[i];
        const struct rvn_item_def *it = rvn_item_catalog_find_name(&camp->items, name);
        if (camp->inv.gold < price) {
          const char *msg = rvn_campaign_dialog_text(camp, g_render.shop.nogold_dlg);
          snprintf(rt->toast, sizeof rt->toast, "%.95s", msg && *msg ? msg : "Not enough gold.");
          rt->toast_ticks = 180u;
        } else if (it) {
          if (rvn_inv_add(&camp->inv, &camp->items, it->type_id, 1u) != 0) {
            snprintf(rt->toast, sizeof rt->toast, "Inventory full.");
            rt->toast_ticks = 180u;
            return;
          }
          camp->inv.gold -= price;
          rvn_app_runtime_play_effect_wav(rt, "gold");
          const char *msg = rvn_campaign_dialog_text(camp, g_render.shop.purchase_dlg);
          if (msg && *msg) snprintf(rt->toast, sizeof rt->toast, "%.95s", msg);
          else snprintf(rt->toast, sizeof rt->toast, "Purchased %.70s", name);
          rt->toast_ticks = 180u;
        }
      } else {
        const uint32_t type = camp->inv.bag[sellable[i]].type_id;
        const struct rvn_item_def *it = rvn_item_catalog_find_type(&camp->items, type);
        const uint32_t value = script_shop_sell_price(it);
        if (rvn_inv_remove(&camp->inv, type, 1u) == 0) {
          camp->inv.gold = UINT32_MAX - camp->inv.gold < value ? UINT32_MAX : camp->inv.gold + value;
          rvn_app_runtime_play_effect_wav(rt, "gold");
          sellable_count = script_shop_sellable_bag_indices(camp, NULL, 0u);
          if ((size_t)g_render.shop.focus >= sellable_count)
            g_render.shop.focus = sellable_count ? (int32_t)sellable_count - 1 : 0;
          script_shop_sync_scroll(sellable_count);
          snprintf(rt->toast, sizeof rt->toast, "Sold %.70s", it ? it->name : "item"); rt->toast_ticks = 180u;
        }
      }
}

static int script_live_on_event(const SDL_Event *event)
{
  struct rvn_app_runtime *rt = g_render.runtime;
  if (!event || !rt || !rt->campaign || rt->coop_active || rt->endless_ready)
    return 0;
  struct rvn_campaign *camp = rt->campaign;
  if (camp->vm.state == RVN_SCRIPT_VM_WAIT_BUYSELL || g_render.shop.active) {
    size_t sellable[RVN_INV_CAP], sellable_count;
    char labels[RVN_INV_CAP][96];
    const char *ptrs[RVN_INV_CAP];
    struct rvn_hud_shop shop;
    script_build_hud_shop(camp, &shop, labels, ptrs, sellable, &sellable_count);
    if (event->type == SDL_MOUSEMOTION ||
        (event->type == SDL_MOUSEBUTTONDOWN && event->button.button == SDL_BUTTON_LEFT)) {
      int32_t fx, fy;
      int x = event->type == SDL_MOUSEMOTION ? event->motion.x : event->button.x;
      int y = event->type == SDL_MOUSEMOTION ? event->motion.y : event->button.y;
      if (script_mouse_to_fb(x, y, &fx, &fy)) {
        int32_t hit = rvn_hud_art_shop_hit(g_render.fb.w, g_render.fb.h, &shop, fx, fy);
        if (hit >= 0) {
          g_render.shop.focus = hit;
          if (event->type == SDL_MOUSEBUTTONDOWN)
            script_shop_activate_focus(camp, sellable, sellable_count);
        } else if (event->type == SDL_MOUSEBUTTONDOWN && hit == -2) {
          g_render.shop.mode ^= 1u; g_render.shop.focus = 0;
          g_render.shop.scroll = 0u;
        } else if (event->type == SDL_MOUSEBUTTONDOWN && hit == -3) {
          g_render.shop.active = 0u;
          rvn_script_vm_finish_buysell(&camp->vm);
          for (uint32_t ai = 0; ai < camp->always_count; ++ai)
            rvn_script_vm_finish_buysell(&camp->always_vms[ai]);
          clear_mouse_steer();
          memset(g_render.hero_move_hold, 0, sizeof g_render.hero_move_hold);
        }
      }
      return 1;
    }
    if (event->type == SDL_MOUSEWHEEL) {
      size_t count = g_render.shop.mode ? sellable_count : g_render.shop.sell_count;
      uint32_t max_scroll = count > 10u ? (uint32_t)(count - 10u) : 0u;
      int64_t delta = event->wheel.y;
      if (event->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) delta = -delta;
      int64_t scroll = (int64_t)g_render.shop.scroll - delta;
      if (scroll < 0) scroll = 0;
      if (scroll > (int64_t)max_scroll) scroll = max_scroll;
      g_render.shop.scroll = (uint32_t)scroll;
      return 1;
    }
    if (event->type != SDL_KEYDOWN)
      return event->type != SDL_QUIT && event->type != SDL_WINDOWEVENT &&
             event->type != SDL_KEYUP && event->type != SDL_MOUSEBUTTONUP &&
             event->type != SDL_CONTROLLERBUTTONUP;
    const SDL_Keycode sym = event->key.keysym.sym;
    size_t count = g_render.shop.mode ? sellable_count : g_render.shop.sell_count;
    if (g_render.shop.focus < 0 || (size_t)g_render.shop.focus >= count) {
      g_render.shop.focus = count ? (int32_t)count - 1 : 0;
      script_shop_sync_scroll(count);
    }
    if (sym == SDLK_ESCAPE) {
      g_render.shop.active = 0u;
      rvn_script_vm_finish_buysell(&camp->vm);
      for (uint32_t ai = 0; ai < camp->always_count; ++ai)
        rvn_script_vm_finish_buysell(&camp->always_vms[ai]);
      clear_mouse_steer();
      memset(g_render.hero_move_hold, 0, sizeof g_render.hero_move_hold);
    } else if (sym == SDLK_TAB) {
      g_render.shop.mode ^= 1u; g_render.shop.focus = 0;
      g_render.shop.scroll = 0u;
    } else if (sym == SDLK_UP && g_render.shop.focus > 0) {
      --g_render.shop.focus;
      script_shop_sync_scroll(count);
    } else if (sym == SDLK_DOWN && (size_t)(g_render.shop.focus + 1) < count) {
      ++g_render.shop.focus;
      script_shop_sync_scroll(count);
    } else if ((sym == SDLK_RETURN || sym == SDLK_KP_ENTER) &&
               g_render.shop.focus >= 0 && (size_t)g_render.shop.focus < count) {
      script_shop_activate_focus(camp, sellable, sellable_count);
    }
    return 1;
  }
  const int wait_choice = rt->campaign->vm.state == RVN_SCRIPT_VM_WAIT_RESPONSE &&
      rt->campaign->vm.choice_count > 0u;
  const int blocking_say = g_render.script_say_ticks > 0u && g_render.script_say_blocking;
  if (!blocking_say && !wait_choice)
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
  } else if (event->type == SDL_MOUSEMOTION && wait_choice) {
    int32_t fx, fy;
    if (rt->hud_art && script_mouse_to_fb(event->motion.x, event->motion.y, &fx, &fy)) {
      struct rvn_hud_dialogue dlg;
      script_build_hud_dialogue(camp, wait_choice, &dlg);
      int32_t hit = rvn_hud_art_dialogue_hit_choice(rt->hud_art, g_render.fb.w, g_render.fb.h,
          g_render.have_hud_font ? &g_render.hud_font : NULL, &dlg, fx, fy);
      if (hit >= 0) g_render.script_choice_focus = hit;
    }
    return 1;
  } else if (event->type == SDL_MOUSEBUTTONDOWN && event->button.button == SDL_BUTTON_LEFT) {
    if (wait_choice) {
      int32_t fx, fy;
      if (rt->hud_art && script_mouse_to_fb(event->button.x, event->button.y, &fx, &fy)) {
        struct rvn_hud_dialogue dlg;
        script_build_hud_dialogue(camp, wait_choice, &dlg);
        int32_t hit = rvn_hud_art_dialogue_hit_choice(rt->hud_art, g_render.fb.w, g_render.fb.h,
            g_render.have_hud_font ? &g_render.hud_font : NULL, &dlg, fx, fy);
        if (hit >= 0) {
          g_render.script_choose_idx = hit;
          g_render.script_choose_req = 1u;
          g_render.script_advance_req = 1u;
        }
      }
    } else {
      g_render.script_advance_req = 1u;
    }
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
  if (g_render.shop.active) {
    struct rvn_hud_shop shop;
    char labels[RVN_INV_CAP][96];
    const char *ptrs[RVN_INV_CAP];
    size_t sellable[RVN_INV_CAP], sellable_count;
    script_build_hud_shop(rt->campaign, &shop, labels, ptrs, sellable, &sellable_count);
    rvn_hud_art_draw_shop(rt->hud_art, fb, g_render.have_hud_font ? &g_render.hud_font : NULL, &shop);
  }
  const int wait_choice = rt->campaign->vm.state == RVN_SCRIPT_VM_WAIT_RESPONSE &&
      rt->campaign->vm.choice_count > 0u;
  if (rt->hud_art && (g_render.script_say_ticks > 0u || wait_choice)) {
    struct rvn_hud_dialogue dlg;
    script_build_hud_dialogue(rt->campaign, wait_choice, &dlg);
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
  int master_doc = rvn_script_bank_find_doc(&camp->scripts, "master");

  int64_t best_d2 = (int64_t)144 * 144 + 1;
  size_t best_trig = SIZE_MAX;

  for (uint32_t i = 1; i < g_render.combatant_count && g_render.npcs; ++i) {
    if (g_render.npcs[i - 1u].script_deleted || g_render.npcs[i - 1u].script_invisible ||
        g_render.combatants[i].hp <= 0)
      continue;
    const int64_t dx = (int64_t)g_render.combatants[i].x - g_render.nav->walker.x;
    const int64_t dy = (int64_t)g_render.combatants[i].y - g_render.nav->walker.y;
    if (llabs(dx) > 144 || llabs(dy) > 144) continue;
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
      if ((doc_idx < 0 || tr->doc_index != (uint32_t)doc_idx) &&
          (master_doc < 0 || tr->doc_index != (uint32_t)master_doc)) continue;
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
    const uint32_t pidx = placement_idx_for_entity((int32_t)i);
    if (pidx >= g_render.placement_count || !g_render.placements[pidx].imagery || !ename[0])
      continue;
    const int64_t dx = (int64_t)g_render.world_ptr->entities[i].x - g_render.nav->walker.x;
    const int64_t dy = (int64_t)g_render.world_ptr->entities[i].y - g_render.nav->walker.y;
    if (llabs(dx) > 144 || llabs(dy) > 144) continue;
    const int64_t d2 = dx * dx + dy * dy;
    if (d2 >= best_d2) continue;

    for (size_t t = 0; t < camp->scripts.trigger_count; ++t) {
      const struct rvn_script_trigger *tr = &camp->scripts.triggers[t];
      if ((doc_idx < 0 || tr->doc_index != (uint32_t)doc_idx) &&
          (master_doc < 0 || tr->doc_index != (uint32_t)master_doc)) continue;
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
