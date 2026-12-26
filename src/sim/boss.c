/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/boss.h"
#include "sim/nav.h"
#include "core/core.h"
#include <ctype.h>
#include <limits.h>
#include <string.h>

static int eq_ci(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) { ++a; ++b; }
    return *a == *b;
}
static void copy_str(char *dst, size_t size, const char *src)
{
    size_t n = strlen(src);
    if (n >= size) n = size - 1;
    memcpy(dst, src, n); dst[n] = '\0';
}
#define COPY(dst, src) copy_str((dst), sizeof(dst), (src))
static void cancel_attack(struct rvn_combatant *c)
{
    if (c->state != RVN_COMBAT_DEAD && c->state != RVN_COMBAT_IDLE) {
        c->state = RVN_COMBAT_IDLE;
        c->state_tick = 0u;
        c->state_duration = 0u;
        c->hit_resolved = 0u;
    }
}
static struct rvn_boss_event *push_ev(struct rvn_boss_system *sys, uint32_t boss, enum rvn_boss_ev_kind kind)
{
    struct rvn_boss_event *e;
    if (sys->event_count >= RVN_BOSS_MAX_EVENTS) return NULL;
    e = &sys->events[sys->event_count++]; memset(e, 0, sizeof(*e));
    e->kind = kind; e->boss_idx = boss; return e;
}
static uint64_t planar_dist_sq(int32_t ax, int32_t ay, int32_t bx, int32_t by)
{
    int64_t dx = (int64_t)ax - bx, dy = (int64_t)ay - by;
    uint64_t x = (uint64_t)(dx < 0 ? -dx : dx), y = (uint64_t)(dy < 0 ? -dy : dy);
    uint64_t xx = x*x, yy = y*y;
    return UINT64_MAX - xx < yy ? UINT64_MAX : xx + yy;
}
static int32_t clamp32(int64_t x) { return x > INT32_MAX ? INT32_MAX : x < INT32_MIN ? INT32_MIN : (int32_t)x; }
static enum rvn_facing facing_toward(const struct rvn_combatant *a, const struct rvn_combatant *b)
{ return rvn_nav_facing_from_delta(clamp32((int64_t)b->x-a->x), clamp32((int64_t)b->y-a->y)); }
static const struct rvn_world_entity *entity(const struct rvn_world *w, uint32_t i)
{ return w && w->entities && i < w->entity_count ? &w->entities[i] : NULL; }
static const char *type_name(const struct rvn_catalog *cat, const struct rvn_world_entity *e)
{
    const struct rvn_catalog_type *t = cat && e ? rvn_catalog_find_type(cat, e->type_id) : NULL;
    return t ? t->name : NULL;
}
uint8_t rvn_boss_classify_name(const char *n)
{
    if (eq_ci(n,"Baez")) return RVN_BOSS_BAEZ;
    if (eq_ci(n,"Solifuge")) return RVN_BOSS_SOLIFUGE;
    if (eq_ci(n,"Jhaga") || eq_ci(n,"Jhaga2")) return RVN_BOSS_JHAGA;
    if (eq_ci(n,"Yhagoro")) return RVN_BOSS_YHAGORO;
    return RVN_BOSS_NONE;
}
void rvn_boss_system_init(struct rvn_boss_system *s) { if (s) memset(s, 0, sizeof(*s)); }
void rvn_boss_system_clear_events(struct rvn_boss_system *s) { if (s) s->event_count = 0; }

void rvn_boss_system_init_world(struct rvn_boss_system *s, struct rvn_combatant *cs, uint32_t count,
                                const struct rvn_world *w, const struct rvn_catalog *cat)
{
    static const char *const audience[] = {"mark","rex","vince","redo","paul","matt","austin","hersh","carl","riz","jason2"};
    uint32_t i, j, k;
    rvn_boss_system_init(s);
    if (!s || !cs || count < 2) return;
    for (i=1; i<count && s->boss_count<RVN_BOSS_MAX_ACTIVE; ++i) {
        struct rvn_combatant *c=&cs[i];
        const struct rvn_world_entity *ent=entity(w,c->world_entity);
        uint8_t bt;
        struct rvn_boss_state *b;
        if (ent && eq_ci(ent->name,"Jhaga1")) continue;
        bt=rvn_boss_classify_name(ent ? ent->name : NULL);
        if (!bt) bt=rvn_boss_classify_name(type_name(cat,ent));
        if (!bt) bt=rvn_boss_classify_name(c->name);
        if (!bt) continue;
        b=&s->bosses[s->boss_count]; b->active=1; b->type=bt; b->combatant_idx=i;
        b->entity_idx=c->world_entity; b->base_z=c->z; b->prev_hp=c->hp; b->prev_player_hp=cs[0].hp;
        b->table_entity_idx=b->ringwall_entity_idx=-1;
        for (j=0;j<RVN_BOSS_BAEZ_AUDIENCE;++j) b->audience_idx[j]=-1;
        for (j=0;j<RVN_BOSS_SOL_SUMMONS;++j) b->summon_idx[j]=-1;
        c->boss_type=bt;
        if (bt==RVN_BOSS_BAEZ) {
            c->boss_flags |= RVN_CF_BOSS|RVN_CF_NODIE|RVN_CF_MAGIC_IMMUNE;
            if (w && w->entities) for (j=0;j<w->entity_count;++j) {
                const struct rvn_world_entity *e=&w->entities[j];
                if (eq_ci(e->name,"ForBreakTable") || eq_ci(type_name(cat,e),"ForBreakTable")) {
                    b->table_entity_idx=(int32_t)j; b->table_pos=(struct rvn_boss_pt){e->x,e->y,e->z};
                    b->table_ramp=(struct rvn_boss_pt){clamp32((int64_t)e->x+32),clamp32((int64_t)e->y+432),clamp32((int64_t)e->z+88)};
                    b->table_jump=(struct rvn_boss_pt){e->x,clamp32((int64_t)e->y+160),e->z};
                    b->table_drop=(struct rvn_boss_pt){e->x,clamp32((int64_t)e->y+350),e->z};
                }
                if (eq_ci(e->name,"ringwall")) b->ringwall_entity_idx=(int32_t)j;
            }
            for (j=1;j<count && b->audience_count<RVN_BOSS_BAEZ_AUDIENCE;++j) {
                const struct rvn_world_entity *e=entity(w,cs[j].world_entity);
                for (k=0;k<RVN_BOSS_BAEZ_AUDIENCE;++k) if (eq_ci(cs[j].name,audience[k]) || (e && eq_ci(e->name,audience[k]))) {
                    b->audience_idx[b->audience_count++]=(int32_t)j; break;
                }
            }
        } else if (bt==RVN_BOSS_SOLIFUGE) {
            c->boss_flags |= RVN_CF_BOSS|RVN_CF_ARMORED; b->ground_timer=240;
        } else if (bt==RVN_BOSS_JHAGA) {
            struct rvn_boss_pt pts[4]; uint64_t ds[4]; unsigned n=0;
            b->state=1; b->timer=240;
            if (w && w->entities && cat) for (j=0;j<w->entity_count;++j) {
                const struct rvn_world_entity *e=&w->entities[j]; uint64_t d; unsigned pos;
                if (!eq_ci(type_name(cat,e),"Waypoint")) continue;
                d=planar_dist_sq(c->x,c->y,e->x,e->y); if (d>1024u*1024u) continue;
                pos=0; while (pos<n && ds[pos]<=d) ++pos;
                if (pos>=4) continue;
                if (n<4) ++n;
                for (k=n-1;k>pos;--k) { ds[k]=ds[k-1]; pts[k]=pts[k-1]; }
                ds[pos]=d; pts[pos]=(struct rvn_boss_pt){e->x,e->y,e->z};
            }
            if (n==4) {
                int64_t x=0,y=0,z=0; unsigned used=0; int slots[4];
                for (j=0;j<4;++j) { x+=pts[j].x; y+=pts[j].y; z+=pts[j].z; }
                b->waypoints[4]=(struct rvn_boss_pt){(int32_t)(x/4),(int32_t)(y/4),(int32_t)(z/4)};
                for (j=0;j<4;++j) {
                    unsigned q=(pts[j].x>b->waypoints[4].x ? 2u:0u)+(pts[j].y>b->waypoints[4].y ? 1u:0u);
                    slots[j]=(used & (1u<<q)) ? -1 : (int)q;
                    if (slots[j]>=0) { used|=1u<<q; b->waypoints[q]=pts[j]; }
                }
                for (j=0;j<4;++j) if (slots[j]<0) for (k=0;k<4;++k) if (!(used&(1u<<k))) { used|=1u<<k; b->waypoints[k]=pts[j]; break; }
                b->has_waypoints=1;
            }
        } else {
            c->boss_flags |= RVN_CF_BOSS|RVN_CF_NO_STAGGER|RVN_CF_HALFDAMAGE_PHYS|RVN_CF_CASTING_PHASE;
            b->phase=0; c->boss_phase=0;
        }
        ++s->boss_count;
    }
}
void rvn_boss_system_register_summon(struct rvn_boss_system *s, uint32_t b, uint32_t slot, int32_t idx)
{ if (s && b<s->boss_count && b<RVN_BOSS_MAX_ACTIVE && slot<RVN_BOSS_SOL_SUMMONS) s->bosses[b].summon_idx[slot]=idx; }
static void vfx(struct rvn_boss_system *s, uint32_t bi, const char *path, int32_t x, int32_t y, int32_t z, uint32_t ticks)
{
    struct rvn_boss_event *e=push_ev(s,bi,RVN_BOSS_EV_VFX);
    if (e) { COPY(e->path,path); e->x=x; e->y=y; e->z=z; e->ticks=ticks; }
}
static void trigger_solifuge_ice(struct rvn_boss_system *s, uint32_t bi, struct rvn_boss_state *b, struct rvn_combatant *c, struct rvn_combatant *cs, uint32_t count)
{
    vfx(s,bi,"Imagery/Magic/Iced.i3d",c->x,c->y,c->z,72);
    b->summons_woken = 1;
    b->ground_timer = 240;
    for (uint32_t k = 0; k < RVN_BOSS_SOL_SUMMONS; ++k) {
        int32_t si = b->summon_idx[k];
        if (si >= 0 && (uint32_t)si < count && cs[si].hp > 0 && cs[si].state != RVN_COMBAT_DEAD) {
            cs[si].boss_flags &= ~RVN_CF_NOAI;
            COPY(cs[si].anim_state, "combat");
        }
    }
    c->z=b->base_z; c->boss_flags &= ~(RVN_CF_FLYING|RVN_CF_INVULNERABLE|RVN_CF_NODIE|RVN_CF_ARMORED);
    cancel_attack(c); c->boss_flags |= RVN_CF_NOAI; b->state=3; b->stun_ticks=72; b->roar_ticks=b->slam_stun_ticks=0; COPY(c->anim_state,"stunned");
}
int rvn_boss_notify_ice_hit(struct rvn_boss_system *s, struct rvn_combatant *cs, uint32_t count, uint32_t idx)
{
    uint32_t i; if (!s || !cs || idx>=count) return 0;
    for (i=0;i<s->boss_count && i<RVN_BOSS_MAX_ACTIVE;++i) {
        struct rvn_boss_state *b=&s->bosses[i]; struct rvn_combatant *c=&cs[idx];
        if (b->active && b->type==RVN_BOSS_SOLIFUGE && b->combatant_idx==idx && c->hp>0 && c->state!=RVN_COMBAT_DEAD) {
            c->iced_ticks=72; if (b->state!=3) { trigger_solifuge_ice(s,i,b,c,cs,count); return 1; } return 0;
        }
    } return 0;
}
int rvn_boss_try_baez_finisher(struct rvn_boss_system *s, struct rvn_combatant *p, struct rvn_combatant *cs, uint32_t count)
{
    uint32_t i; if (!s || !p || !cs || p->hp <= 0 || p->state == RVN_COMBAT_DEAD) return 0;
    for (i=0;i<s->boss_count && i<RVN_BOSS_MAX_ACTIVE;++i) {
        struct rvn_boss_state *b=&s->bosses[i]; struct rvn_combatant *c; struct rvn_boss_event *e;
        if (!b->active || b->type!=RVN_BOSS_BAEZ || b->finisher_phase!=1 || b->combatant_idx>=count) continue;
        c=&cs[b->combatant_idx];
        if (planar_dist_sq(p->x,p->y,c->x,c->y)>180u*180u && (b->table_entity_idx<0 || planar_dist_sq(p->x,p->y,b->table_pos.x,b->table_pos.y)>180u*180u)) continue;
        b->finisher_phase=2; b->finisher_tick=0; b->finisher_dur=45;
        b->wake_pending = (p->boss_flags & RVN_CF_INVULNERABLE) ? 1u : 0u;
        p->boss_flags |= RVN_CF_INVULNERABLE;
        cancel_attack(c); c->boss_flags|=RVN_CF_INVULNERABLE|RVN_CF_NOAI;
        if (b->table_entity_idx>=0) { c->x=b->table_drop.x; c->y=b->table_drop.y; c->z=b->table_drop.z; }
        COPY(c->anim_state,"cdead"); e=push_ev(s,i,RVN_BOSS_EV_PLAYER_ANIM);
        if (e) { COPY(e->name,"sunsetflipper"); e->target_idx=0; e->ticks=45; } return 1;
    } return 0;
}
static int hp_percent(const struct rvn_combatant *c)
{ return c->max_hp>0 ? clamp32((int64_t)c->hp*100/c->max_hp) : 100; }
static void audience_ev(struct rvn_boss_system *s, uint32_t bi, const char *name, int32_t x, int32_t y)
{ struct rvn_boss_event *e=push_ev(s,bi,RVN_BOSS_EV_AUDIENCE_ANIM); if (e) { COPY(e->name,name); e->look_x=x; e->look_y=y; } }
static int32_t approach(int32_t a, int32_t b)
{ int64_t d=(int64_t)b-a; return d>4 ? a+4 : d< -4 ? a-4 : b; }

void rvn_boss_system_step(struct rvn_boss_system *s, struct rvn_combatant *cs, uint32_t count,
                          const uint8_t *passive, const uint8_t *deleted, const uint8_t *invisible,
                          struct rvn_rng *rng)
{
    uint32_t bi, k;
    struct rvn_combatant *p;
    rvn_boss_system_clear_events(s);
    if (!s || !cs || !count) return;
    p = &cs[0];
    for (bi = 0; bi < s->boss_count && bi < RVN_BOSS_MAX_ACTIVE; ++bi) {
        struct rvn_boss_state *b = &s->bosses[bi];
        struct rvn_combatant *c;
        if (!b->active || b->combatant_idx >= count) continue;
        c = &cs[b->combatant_idx];
        if (b->type == RVN_BOSS_SOLIFUGE && (c->hp <= 0 || c->state == RVN_COMBAT_DEAD)) {
            if (!b->death_handled) {
                b->death_handled = 1;
                for (k = 0; k < RVN_BOSS_SOL_SUMMONS; ++k) if (b->summon_idx[k] >= 0) {
                    struct rvn_boss_event *e = push_ev(s, bi, RVN_BOSS_EV_KILL_SUMMON);
                    if (e) { e->target_idx = b->summon_idx[k]; e->summon_slot = (uint8_t)k; }
                    b->summon_idx[k] = -1;
                }
            }
            continue;
        }
        if ((passive && passive[b->combatant_idx]) || (deleted && deleted[b->combatant_idx]) ||
            (invisible && invisible[b->combatant_idx])) continue;
        if (c->hp <= 0 || c->state == RVN_COMBAT_DEAD) continue;
        switch (b->type) {
        case RVN_BOSS_BAEZ: {
            int32_t mx, my;
            static const int thr[4] = {80, 60, 40, 20};
            int pct;
            if (b->finisher_phase == 3u) continue;
            c->boss_flags |= RVN_CF_BOSS | RVN_CF_NODIE | RVN_CF_MAGIC_IMMUNE;
            mx = clamp32(((int64_t)p->x + c->x) / 2);
            my = clamp32(((int64_t)p->y + c->y) / 2);
            if (b->finisher_phase == 0u) {
                char anim[8];
                uint32_t pick = (rng ? rvn_rng_below(rng, 3) : b->audience_ticks) % 3u;
                if (p->hp < b->prev_player_hp) {
                    COPY(anim, "cheera"); anim[5] = (char)('a' + pick); audience_ev(s, bi, anim, mx, my);
                } else if (c->hp < b->prev_hp || p->hp > b->prev_player_hp) {
                    COPY(anim, "booa"); anim[3] = (char)('a' + pick); audience_ev(s, bi, anim, mx, my);
                } else if ((b->audience_ticks % 45u) == 0u) {
                    COPY(anim, "watcha"); anim[5] = (char)('a' + pick); audience_ev(s, bi, anim, mx, my);
                }
                b->prev_hp = c->hp; b->prev_player_hp = p->hp; b->audience_ticks++;
            }
            if (b->finisher_phase == 2u) {
                b->finisher_tick++;
                if (b->finisher_tick == (b->finisher_dur * 53u) / 100u) {
                    struct rvn_boss_event *e = push_ev(s, bi, RVN_BOSS_EV_PROP_STATE);
                    if (e) { e->entity_idx = b->table_entity_idx; e->value = 1; COPY(e->name, "ForBreakTable"); }
                    vfx(s, bi, "Imagery/Misc/Impact.i3d", clamp32((int64_t)b->table_pos.x + 30),
                        clamp32((int64_t)b->table_pos.y + 30), clamp32((int64_t)b->table_pos.z + 80), 20);
                }
                if (b->finisher_tick >= b->finisher_dur) {
                    if (!b->wake_pending) p->boss_flags &= ~RVN_CF_INVULNERABLE;
                    b->wake_pending = 0u;
                    c->boss_flags &= ~(RVN_CF_INVULNERABLE | RVN_CF_NODIE | RVN_CF_NOAI);
                    c->hp = 0; c->state = RVN_COMBAT_DEAD; COPY(c->anim_state, "cdead"); b->finisher_phase = 3u;
                }
                continue;
            }
            if (b->finisher_phase == 1u) {
                c->boss_flags |= RVN_CF_NOAI; c->hp = 1; b->finisher_tick++;
                COPY(c->anim_state, b->finisher_tick <= 20u ? "fakedead" : "cdead");
                if (b->finisher_tick > 240u && planar_dist_sq(p->x, p->y, c->x, c->y) > 420u * 420u) {
                    b->finisher_phase = 0u; b->timer = 90u; c->boss_flags &= ~RVN_CF_NOAI; COPY(c->anim_state, "combat");
                }
                continue;
            }
            if (c->hp <= 1 && b->finisher_phase == 0u && b->timer == 0u) {
                struct rvn_boss_event *e;
                cancel_attack(c); b->finisher_phase = 1u; b->finisher_tick = 0u; c->boss_flags |= RVN_CF_NOAI; COPY(c->anim_state, "fakedead");
                e = push_ev(s, bi, RVN_BOSS_EV_PROP_HIDE);
                if (e) { e->entity_idx = b->ringwall_entity_idx; e->value = 1; COPY(e->name, "ringwall"); }
                audience_ev(s, bi, "walk", mx, my); continue;
            }
            if (b->timer > 0u) --b->timer;
            if (b->stun_ticks > 0u) {
                --b->stun_ticks; c->boss_flags |= RVN_CF_NOAI; COPY(c->anim_state, "stunned");
                if (!b->stun_ticks) { c->boss_flags &= ~RVN_CF_NOAI; COPY(c->anim_state, "combat"); }
                continue;
            }
            pct = hp_percent(c);
            for (k = 0; k < 4; ++k) if (pct <= thr[k] && !(b->stun_mask & (1u << k))) {
                b->stun_mask |= (uint8_t)(1u << k); b->stun_ticks = 72u;
                cancel_attack(c); c->boss_flags |= RVN_CF_NOAI; COPY(c->anim_state, "stunned"); break;
            }
            break;
        }
        case RVN_BOSS_SOLIFUGE: {
            int pct;
            for (k = 0; k < RVN_BOSS_SOL_SUMMONS; ++k) {
                if (b->summon_idx[k] >= 0 &&
                    ((uint32_t)b->summon_idx[k] >= count || cs[b->summon_idx[k]].hp <= 0 ||
                     cs[b->summon_idx[k]].state == RVN_COMBAT_DEAD))
                    b->summon_idx[k] = -1;
            }
            if (c->iced_ticks > 0u && b->state != 3u) { trigger_solifuge_ice(s, bi, b, c, cs, count); continue; }
            if (b->state == 3u) {
                if (b->stun_ticks > 0u) --b->stun_ticks;
                c->boss_flags |= RVN_CF_NOAI; c->boss_flags &= ~RVN_CF_ARMORED;
                if (!b->stun_ticks) { c->boss_flags &= ~RVN_CF_NOAI; c->boss_flags |= RVN_CF_ARMORED; b->state = 0u; COPY(c->anim_state, "combat"); }
                continue;
            }
            if (b->slam_stun_ticks > 0u) {
                --b->slam_stun_ticks; c->boss_flags |= RVN_CF_NOAI | RVN_CF_ARMORED;
                if (!b->slam_stun_ticks) { c->boss_flags &= ~RVN_CF_NOAI; COPY(c->anim_state, "combat"); } continue;
            }
            if (b->roar_ticks > 0u) {
                --b->roar_ticks; c->boss_flags |= RVN_CF_NOAI;
                if (!b->roar_ticks) { c->boss_flags &= ~RVN_CF_NOAI; COPY(c->anim_state, "combat"); } continue;
            }
            pct = hp_percent(c);
            if (b->phase == 0u && pct <= 66) {
                cancel_attack(c); b->phase = 1u; c->boss_phase = 1u; b->roar_ticks = 30u; c->boss_flags |= RVN_CF_NOAI; COPY(c->anim_state, "pissedoff"); continue;
            }
            if (b->phase == 1u && pct <= 33) {
                cancel_attack(c); b->phase = 2u; c->boss_phase = 2u; b->roar_ticks = 30u; c->boss_flags |= RVN_CF_NOAI; COPY(c->anim_state, "pissedoff"); continue;
            }
            if (b->state == 0u) {
                c->boss_flags |= RVN_CF_ARMORED; c->boss_flags &= ~(RVN_CF_FLYING | RVN_CF_INVULNERABLE | RVN_CF_NODIE);
                if (b->phase >= 1u) {
                    if (b->ground_timer > 0u) --b->ground_timer;
                    if (!b->ground_timer) {
                        b->state = 2u; b->ceiling_timer = b->phase >= 2u ? 240u : 120u; b->summons_spawned = b->summons_woken = 0u;
                        cancel_attack(c); c->boss_flags |= RVN_CF_INVULNERABLE | RVN_CF_NODIE | RVN_CF_NOAI | RVN_CF_FLYING;
                        c->z = clamp32((int64_t)b->base_z + 96); COPY(c->anim_state, "skywalkf");
                    }
                }
            } else if (b->state == 2u) {
                if (b->ceiling_timer > 0u) --b->ceiling_timer;
                if (b->ceiling_timer > 16u) { c->x = approach(c->x, p->x); c->y = approach(c->y, p->y); COPY(c->anim_state, "skywalkf"); }
                else { COPY(c->anim_state, "skywalk"); }
                if (b->phase >= 2u && b->ceiling_timer == 192u && !b->summons_spawned) {
                    static const int32_t off[3][2] = {{-96,0},{96,0},{0,96}};
                    b->summons_spawned = 1u;
                    for (k = 0; k < 3; ++k) if (b->summon_idx[k] < 0) {
                        uint32_t pick = rng ? rvn_rng_below(rng, 2) : (k == 2 ? 1u : 0u);
                        struct rvn_boss_event *e = push_ev(s, bi, RVN_BOSS_EV_SPAWN_SUMMON);
                        if (e) {
                            e->summon_slot = (uint8_t)k; e->flags = 1u; e->x = clamp32((int64_t)c->x + off[k][0]);
                            e->y = clamp32((int64_t)c->y + off[k][1]); e->z = b->base_z;
                            COPY(e->name, k == 0 ? (pick ? "Recluse" : "Arakna") : (pick ? "Artikulid" : "Araknid"));
                        }
                    }
                }
                if (b->phase >= 2u && b->ceiling_timer == 168u && !b->summons_woken) {
                    b->summons_woken = 1u;
                    for (k = 0; k < 3; ++k) if (b->summon_idx[k] >= 0 && (uint32_t)b->summon_idx[k] < count) {
                        cs[b->summon_idx[k]].boss_flags &= ~RVN_CF_NOAI; COPY(cs[b->summon_idx[k]].anim_state, "combat");
                    }
                }
                if (b->ceiling_timer == 0u) {
                    b->state = 0u; c->z = b->base_z; c->boss_flags &= ~(RVN_CF_FLYING | RVN_CF_INVULNERABLE | RVN_CF_NODIE);
                    c->boss_flags |= RVN_CF_ARMORED; b->ground_timer = 240u;
                    if (planar_dist_sq(p->x, p->y, c->x, c->y) <= 144u * 144u) {
                        struct rvn_boss_event *e = push_ev(s, bi, RVN_BOSS_EV_PLAYER_KNOCKBACK);
                        if (e) { e->target_idx = 0; e->value = clamp32((int64_t)(c->weapon_damage > 0 ? c->weapon_damage : 54) * 2); e->x = c->x; e->y = c->y; COPY(e->name, "impk"); }
                    }
                    cancel_attack(c); b->slam_stun_ticks = 48u; c->boss_flags |= RVN_CF_NOAI; COPY(c->anim_state, "stunned");
                }
            }
            break;
        }
        case RVN_BOSS_JHAGA:
            if (b->state != 2u) {
                c->boss_flags &= ~RVN_CF_NOAI; if (b->timer > 0u) --b->timer;
                if (!b->timer && b->has_waypoints) { cancel_attack(c); b->state = 2u; b->hop = 0u; b->hop_tick = 0u; c->boss_flags |= RVN_CF_NOAI; }
            } else {
                static const uint8_t hop_order[5] = {0, 3, 1, 2, 4};
                uint32_t idx = b->hop < 5u ? hop_order[b->hop] : 4u;
                if (b->hop_tick == 0u) { vfx(s, bi, "Imagery/Magic/jtele.i3d", c->x, c->y, c->z, 30); COPY(c->anim_state, "cinv2"); }
                if (b->hop_tick == 6u) {
                    c->x = b->waypoints[idx].x; c->y = b->waypoints[idx].y; c->z = b->waypoints[idx].z;
                    vfx(s, bi, "Imagery/Magic/jteled.i3d", c->x, c->y, c->z, 30); COPY(c->anim_state, "combat");
                }
                if (b->hop_tick == 24u) { COPY(c->anim_state, "cinv2"); }
                if (b->hop_tick == 30u) {
                    struct rvn_boss_event *e;
                    c->facing = facing_toward(c, p); e = push_ev(s, bi, RVN_BOSS_EV_CAST_SPELL);
                    if (e) { e->target_idx = 0; COPY(e->name, b->hop < 4u ? "Priest Fireball" : "Priest Fire Wind"); }
                }
                if (b->hop_tick == 36u) { COPY(c->anim_state, "combat"); }
                b->hop_tick++;
                if (b->hop_tick >= 72u) {
                    b->hop_tick = 0u; b->hop++;
                    if (b->hop >= 5u) { b->state = 1u; b->timer = 240u; b->hop = 0u; c->boss_flags &= ~RVN_CF_NOAI; }
                }
            }
            break;
        case RVN_BOSS_YHAGORO: {
            int pct;
            uint8_t want_melee;
            c->boss_flags |= RVN_CF_BOSS | RVN_CF_NO_STAGGER;
            if (p->weapon_mask & RVN_WM_SWORD) p->boss_flags |= RVN_CF_BOSS;
            else if (p->boss_type == RVN_BOSS_NONE) p->boss_flags &= ~RVN_CF_BOSS;
            pct = hp_percent(c); want_melee = ((pct <= 75 && pct > 50) || pct <= 25) ? 1u : 0u;
            if (b->transition_ticks > 0u) {
                --b->transition_ticks; c->boss_flags |= RVN_CF_INVULNERABLE | RVN_CF_NOAI;
                if (!b->transition_ticks) {
                    c->boss_flags &= ~(RVN_CF_INVULNERABLE | RVN_CF_NOAI); b->phase = b->state; c->boss_phase = b->phase;
                    if (b->phase == 0u) { c->boss_flags |= RVN_CF_HALFDAMAGE_PHYS | RVN_CF_CASTING_PHASE; c->boss_flags &= ~RVN_CF_HALFDAMAGE_MAGIC; COPY(c->anim_state, "walk"); }
                    else { c->boss_flags |= RVN_CF_HALFDAMAGE_MAGIC; c->boss_flags &= ~(RVN_CF_HALFDAMAGE_PHYS | RVN_CF_CASTING_PHASE); COPY(c->anim_state, "combat"); }
                }
                continue;
            }
            if (want_melee != b->phase) {
                cancel_attack(c); b->state = want_melee; b->transition_ticks = 24u; c->boss_flags |= RVN_CF_INVULNERABLE | RVN_CF_NOAI;
                COPY(c->anim_state, want_melee ? "walk to combat" : "combat to walk"); continue;
            }
            if (b->phase == 0u) {
                c->boss_flags |= RVN_CF_HALFDAMAGE_PHYS | RVN_CF_CASTING_PHASE; c->boss_flags &= ~RVN_CF_HALFDAMAGE_MAGIC;
                if ((b->aura_ticks % 60u) == 0u) vfx(s, bi, "Imagery/Magic/yenergy.I3D", c->x, c->y, clamp32((int64_t)c->z + 60), 45);
                b->aura_ticks++;
            } else { c->boss_flags |= RVN_CF_HALFDAMAGE_MAGIC; c->boss_flags &= ~(RVN_CF_HALFDAMAGE_PHYS | RVN_CF_CASTING_PHASE); }
            break;
        }
        default: break;
        }
    }
}

uint64_t rvn_boss_system_digest(const struct rvn_boss_system *s)
{
    struct rvn_hash h;
    uint32_t i, j;
    if (!s) return 0;
    rvn_hash_init(&h);
#define HASH_FIELD(obj, field) rvn_hash_u32(&h, (uint32_t)(obj)->field)
#define HASH_POINT(pt) do { rvn_hash_u32(&h, (uint32_t)(pt).x); rvn_hash_u32(&h, (uint32_t)(pt).y); rvn_hash_u32(&h, (uint32_t)(pt).z); } while (0)
    rvn_hash_u32(&h, s->boss_count);
    for (i = 0; i < s->boss_count && i < RVN_BOSS_MAX_ACTIVE; ++i) {
        const struct rvn_boss_state *b = &s->bosses[i];
        HASH_FIELD(b, active); HASH_FIELD(b, type); HASH_FIELD(b, phase); HASH_FIELD(b, state);
        HASH_FIELD(b, combatant_idx); HASH_FIELD(b, entity_idx); HASH_FIELD(b, base_z);
        HASH_FIELD(b, prev_hp); HASH_FIELD(b, prev_player_hp); HASH_FIELD(b, stun_mask);
        HASH_FIELD(b, finisher_phase); HASH_FIELD(b, summons_spawned); HASH_FIELD(b, summons_woken);
        HASH_FIELD(b, stun_ticks); HASH_FIELD(b, roar_ticks); HASH_FIELD(b, ground_timer); HASH_FIELD(b, ceiling_timer); HASH_FIELD(b, slam_stun_ticks);
        HASH_FIELD(b, transition_ticks); HASH_FIELD(b, finisher_tick); HASH_FIELD(b, finisher_dur); HASH_FIELD(b, timer); HASH_FIELD(b, hop_tick);
        HASH_FIELD(b, aura_ticks); HASH_FIELD(b, audience_ticks); HASH_FIELD(b, hop); HASH_FIELD(b, has_waypoints);
        HASH_FIELD(b, wake_pending); HASH_FIELD(b, death_handled); HASH_FIELD(b, table_entity_idx); HASH_FIELD(b, ringwall_entity_idx);
        HASH_POINT(b->table_pos); HASH_POINT(b->table_ramp); HASH_POINT(b->table_jump); HASH_POINT(b->table_drop);
        for (j = 0; j < RVN_BOSS_BAEZ_AUDIENCE; ++j) rvn_hash_u32(&h, (uint32_t)b->audience_idx[j]);
        HASH_FIELD(b, audience_count);
        for (j = 0; j < RVN_BOSS_SOL_SUMMONS; ++j) rvn_hash_u32(&h, (uint32_t)b->summon_idx[j]);
        for (j = 0; j < 5; ++j) HASH_POINT(b->waypoints[j]);
    }
    rvn_hash_u32(&h, s->event_count);
    for (i = 0; i < s->event_count && i < RVN_BOSS_MAX_EVENTS; ++i) {
        const struct rvn_boss_event *e = &s->events[i];
        HASH_FIELD(e, kind); HASH_FIELD(e, boss_idx); HASH_FIELD(e, target_idx); HASH_FIELD(e, entity_idx);
        HASH_FIELD(e, x); HASH_FIELD(e, y); HASH_FIELD(e, z); HASH_FIELD(e, look_x); HASH_FIELD(e, look_y);
        HASH_FIELD(e, value); HASH_FIELD(e, ticks); HASH_FIELD(e, flags); HASH_FIELD(e, summon_slot);
        rvn_hash_bytes(&h, e->name, sizeof(e->name)); rvn_hash_bytes(&h, e->path, sizeof(e->path));
    }
#undef HASH_POINT
#undef HASH_FIELD
    return rvn_hash_digest(&h);
}
