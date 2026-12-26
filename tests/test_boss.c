/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/boss.h"
#include "sim/campaign.h"
#include "sim/spell.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)

static void step(struct rvn_boss_system *s, struct rvn_combatant *c, unsigned n, unsigned ticks)
{
    while (ticks--) rvn_boss_system_step(s, c, n, NULL, NULL, NULL, NULL);
}
static int event(const struct rvn_boss_system *s, enum rvn_boss_ev_kind kind, const char *name)
{
    for (uint32_t i = 0; i < s->event_count; ++i)
        if (s->events[i].kind == kind && (!name || strcmp(s->events[i].name, name) == 0 ||
            strcmp(s->events[i].path, name) == 0)) return 1;
    return 0;
}
static void actors(struct rvn_combatant *c, unsigned n, const char *name)
{
    memset(c, 0, n * sizeof(*c));
    strcpy(c[0].name, "Locke"); strcpy(c[1].name, name);
    for (unsigned i = 0; i < n; ++i) { c[i].hp = c[i].max_hp = 650; c[i].world_entity = i; }
}
static int baez(void)
{
    static const char *const audience[] = {"mark", "rex", "vince", "redo", "paul", "matt", "austin", "hersh", "carl", "riz", "jason2"};
    struct rvn_combatant c[13]; struct rvn_world_entity e[15] = {{0}};
    struct rvn_world w = {0}; struct rvn_boss_system s; struct rvn_boss_state *b;
    actors(c, 13, "Baez");
    for (unsigned i = 0; i < 11; ++i) strcpy(c[i + 2].name, audience[i]);
    strcpy(e[13].name, "ForBreakTable"); strcpy(e[14].name, "ringwall");
    w.entities = e; w.entity_count = 15;
    rvn_boss_system_init_world(&s, c, 13, &w, NULL); b = &s.bosses[0];
    CHECK(s.boss_count == 1 && b->audience_count == 11);
    CHECK((c[1].boss_flags & (RVN_CF_BOSS | RVN_CF_NODIE | RVN_CF_MAGIC_IMMUNE)) == (RVN_CF_BOSS | RVN_CF_NODIE | RVN_CF_MAGIC_IMMUNE));
    --c[0].hp; step(&s, c, 13, 1); CHECK(event(&s, RVN_BOSS_EV_AUDIENCE_ANIM, "cheera"));
    for (unsigned i = 0; i < 4; ++i) {
        c[1].hp = (int32_t)(650 * (80 - 20 * i) / 100);
        step(&s, c, 13, 1);
        CHECK(event(&s, RVN_BOSS_EV_AUDIENCE_ANIM, "boob") || event(&s, RVN_BOSS_EV_AUDIENCE_ANIM, "booa") || event(&s, RVN_BOSS_EV_AUDIENCE_ANIM, "booc"));
        CHECK(b->stun_ticks == 72 && (c[1].boss_flags & RVN_CF_NOAI) && !strcmp(c[1].anim_state, "stunned"));
        step(&s, c, 13, 72); CHECK(!b->stun_ticks && !(c[1].boss_flags & RVN_CF_NOAI));
    }
    c[1].hp = 1; step(&s, c, 13, 1);
    CHECK(b->finisher_phase == 1 && event(&s, RVN_BOSS_EV_PROP_HIDE, "ringwall") && event(&s, RVN_BOSS_EV_AUDIENCE_ANIM, "walk"));
    CHECK(rvn_boss_try_baez_finisher(&s, &c[0], c, 13) == 1);
    CHECK(event(&s, RVN_BOSS_EV_PLAYER_ANIM, "sunsetflipper"));
    CHECK((c[0].boss_flags & RVN_CF_INVULNERABLE) && (c[1].boss_flags & RVN_CF_INVULNERABLE));
    step(&s, c, 13, 23); CHECK(event(&s, RVN_BOSS_EV_PROP_STATE, "ForBreakTable") && event(&s, RVN_BOSS_EV_VFX, "Imagery/Misc/Impact.i3d"));
    step(&s, c, 13, 22); CHECK(c[1].hp == 0 && c[1].state == RVN_COMBAT_DEAD && !strcmp(c[1].anim_state, "cdead"));
    CHECK(!(c[0].boss_flags & RVN_CF_INVULNERABLE) && !(c[1].boss_flags & (RVN_CF_INVULNERABLE | RVN_CF_NODIE)));
    return 0;
}
static int solifuge(void)
{
    struct rvn_combatant c[5]; struct rvn_boss_system s; struct rvn_boss_state *b;
    actors(c, 5, "Solifuge"); c[1].weapon_damage = 50;
    rvn_boss_system_init_world(&s, c, 5, NULL, NULL); b = &s.bosses[0];
    CHECK(c[1].boss_flags & RVN_CF_ARMORED);
    c[1].hp = 429; step(&s, c, 5, 1); CHECK(b->phase == 1 && b->roar_ticks == 30 && !strcmp(c[1].anim_state, "pissedoff"));
    step(&s, c, 5, 30 + 240); CHECK(b->ceiling_timer == 120 && !strcmp(c[1].anim_state, "skywalkf"));
    CHECK((c[1].boss_flags & (RVN_CF_FLYING | RVN_CF_INVULNERABLE | RVN_CF_NODIE | RVN_CF_NOAI)) == (RVN_CF_FLYING | RVN_CF_INVULNERABLE | RVN_CF_NODIE | RVN_CF_NOAI));
    step(&s, c, 5, 120); CHECK(b->slam_stun_ticks == 48 && event(&s, RVN_BOSS_EV_PLAYER_KNOCKBACK, "impk"));
    CHECK(s.events[0].value == 100); step(&s, c, 5, 48);
    c[1].hp = 214; step(&s, c, 5, 1); CHECK(b->phase == 2 && b->roar_ticks == 30);
    step(&s, c, 5, 30 + 240); CHECK(b->ceiling_timer == 240);
    step(&s, c, 5, 48); CHECK(b->ceiling_timer == 192 && s.event_count == 3);
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(s.events[i].kind == RVN_BOSS_EV_SPAWN_SUMMON && s.events[i].summon_slot == i && s.events[i].flags == 1);
        CHECK(i == 0 ? (!strcmp(s.events[i].name, "Arakna") || !strcmp(s.events[i].name, "Recluse")) : (!strcmp(s.events[i].name, "Araknid") || !strcmp(s.events[i].name, "Artikulid")));
        c[i + 2].boss_flags |= RVN_CF_NOAI; rvn_boss_system_register_summon(&s, 0, i, (int32_t)i + 2);
    }
    step(&s, c, 5, 24); CHECK(b->ceiling_timer == 168);
    for (unsigned i = 2; i < 5; ++i) CHECK(!(c[i].boss_flags & RVN_CF_NOAI) && !strcmp(c[i].anim_state, "combat"));
    rvn_boss_system_clear_events(&s); CHECK(rvn_boss_notify_ice_hit(&s, c, 5, 1));
    CHECK(c[1].iced_ticks == 72 && b->stun_ticks == 72 && !(c[1].boss_flags & RVN_CF_ARMORED) && event(&s, RVN_BOSS_EV_VFX, "Imagery/Magic/Iced.i3d"));
    step(&s, c, 5, 72); CHECK(c[1].boss_flags & RVN_CF_ARMORED);
    c[1].hp = 0; step(&s, c, 5, 1); CHECK(s.event_count == 3);
    for (unsigned i = 0; i < 3; ++i) CHECK(s.events[i].kind == RVN_BOSS_EV_KILL_SUMMON && s.events[i].target_idx == (int32_t)i + 2);
    return 0;
}
static int jhaga(void)
{
    struct rvn_combatant c[2]; struct rvn_world_entity e[4] = {{0}};
    struct rvn_catalog_type type = {0}; struct rvn_catalog cat = {0}; struct rvn_world w = {0};
    struct rvn_boss_system s; struct rvn_boss_state *b; const unsigned order[] = {0, 3, 1, 2, 4};
    actors(c, 2, "Jhaga"); strcpy(type.name, "Waypoint"); type.type_id = 1; cat.types = &type; cat.type_count = 1;
    for (unsigned i = 0; i < 4; ++i) { e[i].type_id = 1; e[i].x = i & 2 ? 100 : -100; e[i].y = i & 1 ? 100 : -100; }
    w.entities = e; w.entity_count = 4; rvn_boss_system_init_world(&s, c, 2, &w, &cat); b = &s.bosses[0];
    CHECK(b->has_waypoints && b->waypoints[4].x == 0 && b->waypoints[4].y == 0);
    for (unsigned i = 0; i < 4; ++i) CHECK(b->waypoints[i].x == e[i].x && b->waypoints[i].y == e[i].y);
    step(&s, c, 2, 239); CHECK(b->state == 1 && b->timer == 1 && !(c[1].boss_flags & RVN_CF_NOAI));
    step(&s, c, 2, 1); CHECK(b->state == 2);
    for (unsigned i = 0; i < 5; ++i) {
        step(&s, c, 2, 1); CHECK(event(&s, RVN_BOSS_EV_VFX, "Imagery/Magic/jtele.i3d"));
        step(&s, c, 2, 6); CHECK(event(&s, RVN_BOSS_EV_VFX, "Imagery/Magic/jteled.i3d") && c[1].x == b->waypoints[order[i]].x && c[1].y == b->waypoints[order[i]].y);
        step(&s, c, 2, 24); CHECK(event(&s, RVN_BOSS_EV_CAST_SPELL, i == 4 ? "Priest Fire Wind" : "Priest Fireball"));
        step(&s, c, 2, 41);
    }
    CHECK(b->state == 1 && b->timer == 240 && !(c[1].boss_flags & RVN_CF_NOAI)); return 0;
}
static int yhagoro(void)
{
    struct rvn_combatant c[2]; struct rvn_boss_system s; const int hp[] = {487, 325, 162};
    actors(c, 2, "Yhagoro"); c[0].weapon_mask = RVN_WM_SWORD;
    rvn_boss_system_init_world(&s, c, 2, NULL, NULL);
    CHECK((c[1].boss_flags & (RVN_CF_BOSS | RVN_CF_NO_STAGGER | RVN_CF_HALFDAMAGE_PHYS | RVN_CF_CASTING_PHASE)) == (RVN_CF_BOSS | RVN_CF_NO_STAGGER | RVN_CF_HALFDAMAGE_PHYS | RVN_CF_CASTING_PHASE));
    step(&s, c, 2, 1); CHECK(c[0].boss_flags & RVN_CF_BOSS);
    for (unsigned i = 0; i < 3; ++i) {
        c[1].hp = hp[i]; step(&s, c, 2, 1); CHECK(s.bosses[0].transition_ticks == 24 && (c[1].boss_flags & RVN_CF_INVULNERABLE));
        step(&s, c, 2, 24); CHECK(!(c[1].boss_flags & RVN_CF_INVULNERABLE));
        CHECK(!strcmp(c[1].anim_state, i == 1 ? "walk" : "combat"));
        CHECK(c[1].boss_flags & (i == 1 ? RVN_CF_HALFDAMAGE_PHYS : RVN_CF_HALFDAMAGE_MAGIC));
    }
    return 0;
}
static int determinism(void)
{
    uint64_t a[2], b[2];
    for (unsigned i = 0; i < 2; ++i) {
        struct rvn_combatant c[2]; struct rvn_boss_system s;
        actors(c, 2, "Solifuge"); rvn_boss_system_init_world(&s, c, 2, NULL, NULL);
        c[1].hp = 400; step(&s, c, 2, 300);
        a[i] = rvn_boss_system_digest(&s); b[i] = rvn_combat_digest(c, 2);
    }
    CHECK(a[0] == a[1] && b[0] == b[1]); return 0;
}
static const struct rvn_char_attack *find_attack(const struct rvn_char_catalog *cat, const char *character, const char *spell)
{
    const struct rvn_char_def *d = rvn_char_catalog_find(cat, character);
    if (!d) return NULL;
    for (uint32_t i = 0; i < d->attack_count; ++i) {
        const struct rvn_char_attack *a = &cat->attacks[d->first_attack + i];
        if ((a->flags & RVN_CA_MAGICATTACK) && !strcmp(a->spell_name, spell)) return a;
    }
    return NULL;
}
static int catalog_checks(void)
{
    static const uint8_t text[] =
        "CHARACTER \"Mage\"\nBEGIN\nMAGICFREQ 6, 10\nNOPARALYZE\n"
        "MAGICATTACK \"heal\", 0, 0, 100, 0, 100, \"Heal\", 0, 0, 0, MASTAT_HEALTHLT, 800\n"
        "MAGICATTACK \"drain\", 0x08000000, 0, 100, 10, 50, \"Drain\", 0, 0, 0, MASTAT_MANALT, 20\nEND\n";
    struct rvn_char_catalog cat = {0}; struct rvn_combatant c = {0};
    const struct rvn_char_attack *a = NULL; const struct rvn_char_def *d; char name[64];
    CHECK(rvn_char_catalog_load_buf(text, sizeof text - 1, &cat) == 0);
    d = rvn_char_catalog_find(&cat, "Mage"); CHECK(d && d->no_paralyze && d->magic_freq_min == 6 && d->magic_freq_max == 10);
    a = find_attack(&cat, "Mage", "Heal"); CHECK(a && a->mastat_kind == RVN_MASTAT_HEALTHLT && a->mastat_val == 800);
    a = find_attack(&cat, "Mage", "Drain"); CHECK(a && a->mastat_kind == RVN_MASTAT_MANALT && a->mastat_val == 20 && (a->flags & RVN_CA_WALKMODE));
    c.char_idx = rvn_char_catalog_index(&cat, "Mage"); c.hp = 799; c.mana = 19;
    CHECK(rvn_combat_select_magic_attack(&c, &cat, 20, 0, NULL, &a) && !strcmp(a->spell_name, "Heal"));
    CHECK(rvn_combat_select_magic_attack(&c, &cat, 20, 1, NULL, &a) && !strcmp(a->spell_name, "Drain"));
    CHECK(!rvn_combat_select_magic_attack(&c, &cat, 51, 1, NULL, &a));
    c.hp = 800; c.mana = 20;
    CHECK(!rvn_combat_select_magic_attack(&c, &cat, 20, 0, NULL, &a));
    CHECK(!rvn_combat_select_magic_attack(&c, &cat, 20, 1, NULL, &a));
    rvn_char_catalog_free(&cat);
    CHECK(rvn_spell_is_summon_name("SummonArtikulid", name, sizeof name) && !strcmp(name, "Artikulid"));
    CHECK(rvn_spell_is_summon_name("SummonArakna", name, sizeof name) && !strcmp(name, "Arakna"));
    CHECK(rvn_spell_is_summon_name("SummonDark Revenant", name, sizeof name) && !strcmp(name, "Dark Revenant"));
    return 0;
}
static int has_world_entity(const struct rvn_world *w, const struct rvn_catalog *cat, const char *name)
{
    for (uint32_t i = 0; i < w->entity_count; ++i) {
        const struct rvn_world_entity *ent = &w->entities[i];
        const struct rvn_catalog_type *type = rvn_catalog_find_type(cat, ent->type_id);
        if (!strcasecmp(ent->name, name) || (type && !strcasecmp(type->name, name))) return 1;
    }
    return 0;
}
static int has_script_owner(const struct rvn_script_bank *bank, const char *doc_name, const char *owner)
{
    int doc = rvn_script_bank_find_doc(bank, doc_name);
    if (doc < 0) return 0;
    for (size_t i = 0; i < bank->trigger_count; ++i)
        if (bank->triggers[i].doc_index == (uint32_t)doc && !strcasecmp(bank->triggers[i].owner, owner)) return 1;
    return 0;
}
static int retail(const char *root)
{
    struct rvn_vfs mod_vfs, res_vfs, img_vfs; struct rvn_char_catalog chars = {0}; struct rvn_spell_catalog spells = {0};
    struct rvn_campaign camp; struct rvn_world world = {0}; int result = 1;
    static const char *const dragons[] = {"Green Dragon", "White Dragon", "Blue Dragon", "Red Dragon"};
    static const char *const dragon_attacks[] = {"Green Dragon Attack", "White Dragon Attack", "Blue Dragon Attack", "Red Dragon Attack"};
    static const char *const variants[] = {"YManadrain", "Priest Fireball", "Priest Fire Wind", "SummonOgrok ", "priest Bolt"};
    static const struct { int level; const char *name; } entities[] = {
        {0, "ForBreakTable"}, {0, "ringwall"}, {0, "Baez"}, {3, "Sidious"}, {3, "boss1dummy"},
        {4, "Widowett"}, {5, "PedOne"}, {5, "PedTwo"}, {5, "PedThree"}, {5, "PedFour"},
        {5, "PedFive"}, {5, "PedSix"}, {31, "Solifuge"}, {31, "soldoor"}, {31, "SOLDUMMY"},
        {49, "JHAGA2"}, {49, "JHAGADUMMY"}, {58, "Yhagoro"}, {58, "yourmoms"}
    };
    static const struct { const char *doc, *owner; } owners[] = {
        {"forest", "CHIEF2"}, {"tower", "BOSS1DUMMY"}, {"ruins", "PedOne"}, {"ruins", "PedTwo"},
        {"ruins", "PedThree"}, {"ruins", "PedFour"}, {"ruins", "PedFive"}, {"ruins", "PedSix"},
        {"cave", "SOLDUMMY"}, {"dungeon", "JHAGADUMMY"}, {"labyrinth", "YOURMOMS"}
    };
    const struct rvn_char_def *d; const struct rvn_char_attack *a;
#define RETAIL_CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); goto cleanup; } } while (0)
#undef CHECK
#define CHECK(c) RETAIL_CHECK(c)
    rvn_vfs_init(&mod_vfs); rvn_vfs_init(&res_vfs); rvn_vfs_init(&img_vfs);
    rvn_campaign_init(&camp, "Ahkuilon", 1);
    CHECK(rvn_vfs_mount_zip_under(&mod_vfs, root, "Modules/Ahkuilon.rvm") == RVN_VFS_OK);
    CHECK(rvn_vfs_mount_zip_under(&res_vfs, root, "resources.rvr") == RVN_VFS_OK);
    CHECK(rvn_vfs_mount_zip_under(&img_vfs, root, "imagery.rvi") == RVN_VFS_OK);
    CHECK(rvn_char_catalog_load_vfs(&img_vfs, "char.def", &chars) == 0);
    CHECK(rvn_spell_catalog_load_vfs(&res_vfs, "spell.def", &spells) == 0);
    CHECK(rvn_campaign_load_vfs(&camp, &mod_vfs, &res_vfs, &img_vfs, NULL) == RVN_CAMPAIGN_OK);
    d = rvn_char_catalog_find(&chars, "Sidious"); CHECK(d && d->no_paralyze && find_attack(&chars, "Sidious", "Sid Dragon Attack"));
    for (unsigned i = 0; i < 4; ++i) CHECK(find_attack(&chars, dragons[i], dragon_attacks[i]));
    CHECK(find_attack(&chars, "Spider Queen", "SummonArtikulid")); CHECK(find_attack(&chars, "Widowett", "SummonArakna"));
    d = rvn_char_catalog_find(&chars, "Jhaga"); CHECK(d && d->no_paralyze);
    CHECK(find_attack(&chars, "Jhaga", "SummonDark Revenant") && find_attack(&chars, "Jhaga", "SummonAcolyte") && find_attack(&chars, "Jhaga", "SummonCinderate"));
    a = find_attack(&chars, "Jhaga", "HighPriest Heal"); CHECK(a && a->mastat_kind == RVN_MASTAT_HEALTHLT && a->mastat_val == 800);
    d = rvn_char_catalog_find(&chars, "Yhagoro"); CHECK(d && d->no_paralyze);
    a = find_attack(&chars, "Yhagoro", "YManadrain"); CHECK(a && a->mastat_kind == RVN_MASTAT_MANALT);
    for (unsigned i = 0; i < 5; ++i) CHECK(rvn_spell_find_variant_by_name(&spells, variants[i]) >= 0);
    d = rvn_char_catalog_find(&chars, "Baez"); CHECK(d && d->no_paralyze);
    d = rvn_char_catalog_find(&chars, "Solifuge"); CHECK(d && d->no_paralyze);
    for (size_t i = 0; i < sizeof entities / sizeof entities[0]; ++i) {
        if (i == 0 || entities[i].level != entities[i - 1].level)
            CHECK(rvn_world_load_vfs(&mod_vfs, entities[i].level, &world) == RVN_WORLD_OK);
        CHECK(has_world_entity(&world, &camp.catalog, entities[i].name));
        if (entities[i].level == 49 && !strcmp(entities[i].name, "JHAGA2")) {
            struct rvn_combatant cs[2]; struct rvn_boss_system sys;
            actors(cs, 2, "JHAGA2");
            for (uint32_t j = 0; j < world.entity_count; ++j) {
                const struct rvn_catalog_type *type = rvn_catalog_find_type(&camp.catalog, world.entities[j].type_id);
                if (!strcasecmp(world.entities[j].name, "JHAGA2") || (type && !strcasecmp(type->name, "JHAGA2"))) {
                    cs[1].world_entity = j;
                    cs[1].x = world.entities[j].x;
                    cs[1].y = world.entities[j].y;
                    cs[1].z = world.entities[j].z;
                    break;
                }
            }
            rvn_boss_system_init_world(&sys, cs, 2, &world, &camp.catalog);
            CHECK(sys.boss_count == 1 && sys.bosses[0].type == RVN_BOSS_JHAGA && sys.bosses[0].has_waypoints == 1);
        }
    }
    for (size_t i = 0; i < sizeof owners / sizeof owners[0]; ++i)
        CHECK(has_script_owner(&camp.scripts, owners[i].doc, owners[i].owner));
    result = 0;
cleanup:
    rvn_world_free(&world); rvn_campaign_free(&camp);
    rvn_spell_catalog_free(&spells); rvn_char_catalog_free(&chars);
    rvn_vfs_destroy(&mod_vfs); rvn_vfs_destroy(&res_vfs); rvn_vfs_destroy(&img_vfs);
#undef CHECK
#undef RETAIL_CHECK
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); return 1; } } while (0)
    return result;
}
int main(void)
{
    CHECK(catalog_checks() == 0); if (getenv("RVN_OWNER_DIR")) CHECK(retail(getenv("RVN_OWNER_DIR")) == 0);
    CHECK(baez() == 0); CHECK(solifuge() == 0); CHECK(jhaga() == 0); CHECK(yhagoro() == 0); CHECK(determinism() == 0);
    return 0;
}
