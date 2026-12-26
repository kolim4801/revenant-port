/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include "ai/ai.h"
#include "core/core.h"
#include "sim/combat.h"
#include "sim/campaign.h"
#include "sim/walkmap.h"
#include "sim/world.h"
#include "sim/script.h"
#include "vfs/vfs.h"
#include "sim/item.h"
#include "sim/spell.h"
#include "sim/persist.h"
#include "fmt/save.h"
#include "render/actor3d.h"
#include "render/render.h"
#include "ui/hud_art.h"
#include "ui/screen.h"
#include "ui/ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); return EXIT_FAILURE; } } while (0)

static int test_ai_can_see_and_hear(void)
{
    struct rvn_char_def d = {.sight_min=50, .sight_max=100, .sight_range=300,
        .sight_angle=48, .hear_min=50, .hear_max=100, .hear_range=200};
    const int xy[4][2] = {{0,-100},{100,0},{0,100},{-100,0}};
    for (int i=0; i<4; ++i) {
        CHECK(rvn_ai_retail_can_see(&d,0,0,0,(uint8_t)(i*64),xy[i][0],xy[i][1],0,100,0,NULL)==1);
        CHECK(rvn_ai_retail_can_see(&d,0,0,0,(uint8_t)(i*64),-xy[i][0],-xy[i][1],0,100,0,NULL)==0);
    }
    CHECK(!rvn_ai_retail_can_see(&d,0,0,0,0,0,-100,0,100,1,NULL));
    d.flags=RVN_CHARF_INFRAVISION;
    CHECK(rvn_ai_retail_can_see(&d,0,0,0,0,0,-100,0,0,0,NULL));
    d.flags=RVN_CHARF_LIGHTBLIND;
    CHECK(!rvn_ai_retail_can_see(&d,0,0,0,0,0,-100,0,100,0,NULL));
    CHECK(rvn_ai_retail_can_see(&d,0,0,0,0,0,-100,0,0,0,NULL));
    CHECK(rvn_ai_retail_can_hear(&d,0,0,0,100,0,0,100,0));
    CHECK(!rvn_ai_retail_can_hear(&d,0,0,0,201,0,0,100,0));
    CHECK(!rvn_ai_retail_can_hear(&d,0,0,0,100,0,0,100,1));
    CHECK(!rvn_ai_retail_can_hear(&d,0,0,0,100,0,0,0,0));
    struct rvn_walkmap wm; uint8_t cells[256];
    memset(cells, 1, sizeof cells); rvn_walkmap_init(&wm); d.flags = 0;
    CHECK(rvn_walkmap_stamp_grid(&wm, -64, -192, -1, 0, 0, 0, cells, 16, 16) == RVN_WALK_OK);
    CHECK(rvn_ai_retail_can_see(&d,0,0,0,0,0,-128,0,100,0,&wm) == 1);
    uint8_t wall = 255;
    CHECK(rvn_walkmap_stamp_grid(&wm, 0, -64, 0, 0, 0, 0, &wall, 1, 1) == RVN_WALK_OK);
    CHECK(rvn_ai_retail_can_see(&d,0,0,0,0,0,-128,0,100,0,&wm) == 0);
    rvn_walkmap_free(&wm);
    struct rvn_walkmap wm2; uint8_t floor[64];
    memset(floor, 1, sizeof floor); rvn_walkmap_init(&wm2);
    CHECK(rvn_walkmap_stamp_grid(&wm2, 0, 0, -1, 0, 0, 0, floor, 8, 8) == RVN_WALK_OK);
    CHECK(rvn_ai_has_walkmap_los(&wm2, 8, 8, 50, 72, 72, 50) == 1);
    CHECK(rvn_walkmap_stamp_grid(&wm2, 16, 32, 0, 0, 0, 0, &wall, 1, 1) == RVN_WALK_OK);
    CHECK(rvn_walkmap_stamp_grid(&wm2, 32, 16, 0, 0, 0, 0, &wall, 1, 1) == RVN_WALK_OK);
    CHECK(rvn_ai_has_walkmap_los(&wm2, 8, 8, 50, 72, 72, 50) == 0);
    rvn_walkmap_free(&wm2);
    struct rvn_walkmap wm3;
    rvn_walkmap_init(&wm3);
    CHECK(rvn_walkmap_stamp_grid(&wm3, 0, 0, -1, 0, 0, 0, floor, 8, 8) == RVN_WALK_OK);
    CHECK(rvn_ai_has_walkmap_los(&wm3, 32, 32, 50, 0, 64, 50) == 1);
    CHECK(rvn_walkmap_stamp_grid(&wm3, 16, 32, 0, 0, 0, 0, &wall, 1, 1) == RVN_WALK_OK);
    CHECK(rvn_ai_has_walkmap_los(&wm3, 32, 32, 50, 0, 64, 50) == 0);
    rvn_walkmap_free(&wm3);
    struct rvn_walkmap wm4;
    rvn_walkmap_init(&wm4);
    CHECK(rvn_walkmap_stamp_grid(&wm4, -64, -192, -1, 0, 0, 0, cells, 16, 16) == RVN_WALK_OK);
    CHECK(rvn_ai_has_walkmap_los(&wm4, 0, 0, 50, 0, -128, 150) == 1);
    uint8_t ridge = 120;
    CHECK(rvn_walkmap_stamp_grid(&wm4, 0, -64, 0, 0, 0, 0, &ridge, 1, 1) == RVN_WALK_OK);
    CHECK(rvn_ai_has_walkmap_los(&wm4, 0, 0, 50, 0, -128, 150) == 0);
    rvn_walkmap_free(&wm4);
    return EXIT_SUCCESS;
}

static int test_ai_freq_and_flank(void)
{
    struct rvn_rng a,b;
    CHECK(rvn_ai_retail_freq_ticks(50,50,30,NULL)==15);
    CHECK(rvn_ai_retail_freq_ticks(1,1,24,NULL)==1);
    rvn_rng_seed(&a,42); rvn_rng_seed(&b,42);
    for (int i=0; i<100; ++i) {
        uint32_t v=rvn_ai_retail_freq_ticks(20,80,30,&a);
        CHECK(v>=6 && v<=24 && v==rvn_ai_retail_freq_ticks(20,80,30,&b));
    }
    CHECK(rvn_ai_flank_strafe_dir(0,0,100,0,50,64)==-1);
    CHECK(rvn_ai_flank_strafe_dir(0,0,100,0,50,-64)==1);
    CHECK(rvn_ai_flank_strafe_dir(0,0,100,0,50,50)==0);
    CHECK(rvn_ai_flank_strafe_dir(0,0,100,0,50,0)==0);
    CHECK(rvn_ai_flank_strafe_dir(0,0,100,0,-64,50)==0);
    return EXIT_SUCCESS;
}

static int test_combat_multiword_and_weapontype(void)
{
    static const char text[] =
        "CHARACTER \"Pale Ogrok\"\nBEGIN\nWEAPONTYPE 3\nGROUPS \"Pale Ogrok\"\nENEMIES \"Vashar,player\"\nCOMBATRANGE 180\nRETREATAT 40\nRETREATFOR 90\nEND\n"
        "CHARACTER \"Vashar\"\nBEGIN\nGROUPS \"Vashar\"\nENEMIES \"Pale Ogrok\"\nEND\n"
        "CHARACTER \"Green\"\nBEGIN\nENEMIES \"Earth Golem\"\nEND\n"
        "CHARACTER \"Earth Golem\"\nBEGIN\nGROUPS \"Earth Golem\"\nEND\n";
    struct rvn_char_catalog cat={0}; struct rvn_combat_rules rules; struct rvn_combatant npc;
    CHECK(rvn_char_catalog_load_buf((const uint8_t *)text,sizeof text-1,&cat)==0);
    const struct rvn_char_def *p=rvn_char_catalog_find(&cat,"Pale Ogrok"), *v=rvn_char_catalog_find(&cat,"Vashar");
    const struct rvn_char_def *g=rvn_char_catalog_find(&cat,"Green"), *e=rvn_char_catalog_find(&cat,"Earth Golem");
    CHECK(p && v && g && e);
    CHECK(rvn_char_is_hostile(p,v,0) && rvn_char_is_hostile(g,e,0));
    CHECK(!rvn_char_is_hostile(g,v,0) && !rvn_char_is_hostile(p,e,0));
    rvn_combat_rules_defaults(&rules); rvn_combatant_init(&npc,&rules,&cat,"Pale Ogrok",1,0);
    CHECK(npc.weapon_mask==RVN_WM_BLUDGEON);
    rvn_char_catalog_free(&cat); return EXIT_SUCCESS;
}

static const struct rvn_char_attack *find_attack(const struct rvn_char_catalog *cat,
                                                  const struct rvn_char_def *def,
                                                  const char *name)
{
    for (uint32_t i = 0; i < def->attack_count; ++i) {
        const struct rvn_char_attack *a = &cat->attacks[def->first_attack + i];
        if (!strcmp(a->anim_name, name)) return a;
    }
    return NULL;
}

static int check_auto_chain(const struct rvn_char_catalog *cat,
                            const struct rvn_combat_rules *rules, const char *character,
                            const char *const *names, size_t count)
{
    struct rvn_combatant actor;
    rvn_combatant_init(&actor, rules, cat, character, 1, 0);
    CHECK(rvn_combat_start_named_attack(&actor, cat, names[0]) == 0);
    size_t next = 1;
    for (unsigned tick = 0; tick < 2000 && next < count; ++tick) {
        rvn_combat_step(&actor, 1, rules, cat, NULL, 0);
        if (!strcmp(actor.anim_state, names[next])) ++next;
        else CHECK(!strcmp(actor.anim_state, names[next - 1]));
    }
    CHECK(next == count);
    return EXIT_SUCCESS;
}

static int test_combat_retail_attack_rules(void)
{
    static const char text[] =
        "#define AUTO 0x8000\n#define PLAY 0x1000000\n#define NOMISS 0x1000\n"
        "CHARACTER \"Fighter\"\nBEGIN\nGROUPS \"beast\"\nENEMIES \"player\"\nWEAPONDAMAGE 1\n"
        "ATTACK \"opener\", AUTO, 1, \"\", \"\", \"\", \"\", 2, 2, 6, 0, 0, 130, 0, 130, 128, 0, 0, 0, 1, 0, 100, 0, 0\n"
        "ATTACK \"followup\", AUTO, 1, \"\", \"\", \"\", \"opener\", 2, 2, 6, 0, 0, 130, 0, 130, 128, 0, 0, 0, 1, 0, 100, 0, 0\n"
        "ATTACK \"finisher\", 0, 0, \"\", \"\", \"\", \"followup\", 2, 2, 6, 0, 0, 130, 0, 130, 128, 0, 0, 0, 1, 0, 100, 0, 0\n"
        "ATTACK \"sidestepl\", PLAY | NOMISS, 0, \"\", \"\", \"\", \"\", 2, 2, 6, 0, 0, 130, 0, 130, 128, 0, 0, 0, 1, 0, 100, 0, 0\n"
        "ATTACK \"heavy\", 0, 1, \"\", \"blockedanim\", \"whiffanim\", \"\", 2, 2, 6, 0, 0, 130, 0, 130, 128, 0, 0, 0, 1, 0, 100, 0, 0\n"
        "IMPACT \"impfly\", 0x21, \"\", 20, 0, 10000, 30, 6\nEND\n"
        "CHARACTER \"Target\"\nBEGIN\nGROUPS \"player\"\nHEALTH 10000\nEND\n";
    struct rvn_char_catalog cat = {0};
    struct rvn_combat_rules rules;
    struct rvn_combatant actors[2];
    struct rvn_rng rng;
    const char *chain[] = {"opener", "followup", "finisher"};
    CHECK(rvn_char_catalog_load_buf((const uint8_t *)text, sizeof text - 1, &cat) == 0);
    const struct rvn_char_def *def = rvn_char_catalog_find(&cat, "Fighter");
    CHECK(def != NULL);
    for (size_t i = 0; i < 3; ++i) {
        const struct rvn_char_attack *a = find_attack(&cat, def, chain[i]);
        CHECK(a && !strcmp(a->chain_name, i ? chain[i - 1] : ""));
    }
    rvn_combat_rules_defaults(&rules);
    CHECK(check_auto_chain(&cat, &rules, "Fighter", chain, 3) == EXIT_SUCCESS);
    rvn_rng_seed(&rng, 123);
    int saw_play = 0;
    for (unsigned i = 0; i < 1000; ++i) {
        rvn_combatant_init(&actors[0], &rules, &cat, "Fighter", 1, 0);
        rvn_combatant_init(&actors[1], &rules, &cat, "Target", 1, 0);
        actors[1].y = 16;
        CHECK(rvn_combat_start_attack_rng(&actors[0], &cat, 0, 16, &rng) == 0);
        CHECK(strcmp(actors[0].anim_state, "followup") && strcmp(actors[0].anim_state, "finisher"));
        if (!actors[0].active_is_playanim) continue;
        saw_play = 1;
        CHECK(!strcmp(actors[0].anim_state, "sidestepl") && actors[0].hit_resolved == 1);
        int32_t hp = actors[1].hp;
        while (actors[0].state != RVN_COMBAT_IDLE)
            rvn_combat_step(actors, 2, &rules, &cat, &rng, 0);
        CHECK(actors[1].hp == hp && actors[0].last_was_playanim == 1);
        CHECK(rvn_combat_start_attack_rng(&actors[0], &cat, 0, 16, &rng) == 0);
        CHECK(!actors[0].active_is_playanim);
    }
    CHECK(saw_play);
    rvn_combatant_init(&actors[0], &rules, &cat, "Fighter", 1, 0);
    CHECK(rvn_combat_start_named_attack(&actors[0], &cat, "heavy") == 0);
    for (int i = 0; i < 2; ++i) rvn_combat_step(actors, 1, &rules, &cat, NULL, 0);
    CHECK(!strcmp(actors[0].anim_state, "whiffanim"));
    rvn_combatant_init(&actors[0], &rules, &cat, "Fighter", 1, 0);
    rvn_combatant_init(&actors[1], &rules, &cat, "Target", 1, 0);
    actors[1].y = 16; actors[0].attack_mod = 10000;
    CHECK(rvn_combat_start_named_attack(&actors[0], &cat, "heavy") == 0);
    for (int i = 0; i < 2; ++i) rvn_combat_step(actors, 2, &rules, &cat, NULL, 0);
    CHECK(actors[1].knockback_ticks > 0 && actors[1].state_duration == 20);
    int32_t x = actors[1].x, y = actors[1].y;
    rvn_combat_step(actors, 2, &rules, &cat, NULL, 0);
    CHECK(actors[1].x != x || actors[1].y != y);
    rvn_char_catalog_free(&cat);
    return EXIT_SUCCESS;
}

static int q_item(void *u, const char *a, const char *i)
{ (void)u; (void)a; (void)i; return 1; }
static int q_stat(void *u, const char *a, const char *s, int32_t *v)
{ (void)u; (void)a; (void)s; *v = 2; return 1; }
static int q_pos(void *u, const char *a, int32_t *x, int32_t *y, int32_t *z)
{
    (void)u; *x = 100;
    *y = strcmp(a, "Target") == 0 ? 100 : 0; *z = 0; return 1;
}
static int q_str(void *u, const char *a, const char *p, char *b, size_t n)
{ (void)u; (void)a; (void)p; snprintf(b, n, "slash"); return 1; }
static int q_face(void *u, const char *a, uint8_t *f)
{ (void)u; (void)a; *f = 0; return 1; }
static const struct rvn_script_query_ctx query = {
    .get_item_amount=q_item, .get_actor_stat=q_stat, .get_actor_pos=q_pos,
    .get_actor_str=q_str, .get_actor_face=q_face
};

static int test_script_parity_synthetic(void)
{
    static const char src[] = "DATA\nBEGIN\nNUMBER foo 42\nEND\n"
        "ALWAYS\nBEGIN\nADDAT 100 200 FIREFLASH\nADDAT UNSETX UNSETY FIREFLASH\n"
        "GOTORELATIVEDISTANCE Ref 50 0\nWAIT BUYSELL\nEND\n"
        "ACTIVATE Hero\nBEGIN\nSETPROTOVARIABLE px Hero . POSITION . X\n"
        "SETPROTOVARIABLE dist Hero . GETDIST Target\nADDAT px 200 FIREFLASH\n"
        "IF Hero . LASTATTACK = \"slash\" AND Hero . ISOUTSIDE Gate = 1 AND Hero . ISATRELATIVEDISTANCE Ref 50 0 = 1 AND Hero . POSITION . X = 100 AND Hero . STAT \"LEVEL\" >= 2 AND Hero . GETITEMAMOUNT \"Key\" = 1 OR foo = 0\n"
        "BEGIN\nTOGGLE AI 0\nTOGGLE INVISIBLE 1\nTOGGLE NOWALK 0\nTOGGLE PAUSE 1\n"
        "STATE = 1\nSPECIFICATTACK \"slash\"\nOPERATE\nSETFROMEXIT\nGIVE\nINCIDENTALS off\nBUYSELLINIT\nBUYSELLSCREEN\nEND\n"
        "IF ( foo = 0 OR foo = 42 ) AND ( px = 100 )\nBEGIN\nTOGGLE PARENTRUE 1\nEND\n"
        "IF ( foo = 0 OR foo = 1 ) AND foo = 42\nBEGIN\nTOGGLE PARENFALSE 1\nEND\n"
        "WAIT RESPCTRLON\nEND\n";
    struct rvn_script_bank bank; struct rvn_script_vm vm; int32_t v;
    rvn_script_bank_init(&bank);
    CHECK(rvn_script_bank_add_bytes(&bank,"synthetic.s",(const uint8_t *)src,sizeof src-1)==RVN_SCRIPT_OK);
    rvn_script_vm_init(&vm,&bank);
    CHECK(rvn_script_vm_apply_bank_defaults(&vm)==RVN_SCRIPT_OK);
    CHECK(rvn_script_vm_get_var(&vm,"foo",&v) && v==42);
    const struct rvn_script_trigger *t=rvn_script_bank_find_trigger(&bank,RVN_SCRIPT_TRIG_ALWAYS,NULL,0,NULL);
    CHECK(t && rvn_script_vm_start(&vm,t)==RVN_SCRIPT_OK);
    CHECK(rvn_script_vm_step(&vm,NULL)==RVN_SCRIPT_OK);
    CHECK(vm.event_count==3 && vm.events[0].kind==RVN_SCRIPT_EV_ADD && vm.events[0].value==1 && (vm.events[0].flags & RVN_SCRIPT_EVF_2D) && vm.events[0].x==100 && vm.events[0].y==200);
    CHECK(vm.events[1].kind==RVN_SCRIPT_EV_ADD && vm.events[1].value<0);
    CHECK(vm.events[2].kind==RVN_SCRIPT_EV_GOTO && vm.events[2].value==1 && (vm.events[2].flags & RVN_SCRIPT_EVF_POLAR));
    CHECK(vm.state==RVN_SCRIPT_VM_WAIT_BUYSELL);
    rvn_script_vm_finish_buysell(&vm); CHECK(rvn_script_vm_step(&vm,NULL)==RVN_SCRIPT_OK && vm.state==RVN_SCRIPT_VM_DONE);
    rvn_script_vm_clear_events(&vm);
    t=rvn_script_bank_find_trigger(&bank,RVN_SCRIPT_TRIG_ACTIVATE,"Hero",0,NULL);
    CHECK(t && rvn_script_vm_start(&vm,t)==RVN_SCRIPT_OK);
    CHECK(rvn_script_vm_step(&vm,&query)==RVN_SCRIPT_OK);
    CHECK(rvn_script_vm_get_var(&vm,"px",&v) && v==100);
    CHECK(rvn_script_vm_get_var(&vm,"dist",&v) && v==100);
    CHECK(vm.event_count==14);
    CHECK(vm.events[0].kind==RVN_SCRIPT_EV_ADD && vm.events[0].value==1 && (vm.events[0].flags & RVN_SCRIPT_EVF_2D) && vm.events[0].x==100 && vm.events[0].y==200);
    const char *keys[]={"AI","INVISIBLE","NOWALK","PAUSE"};
    const int vals[]={0,1,0,1};
    for (int i=0;i<4;++i) CHECK(vm.events[i+1].kind==RVN_SCRIPT_EV_TOGGLE && !strcmp(vm.events[i+1].key,keys[i]) && vm.events[i+1].value==vals[i]);
    CHECK(vm.events[5].kind==RVN_SCRIPT_EV_STATE && !strcmp(vm.events[5].text,"1"));
    const char *commands[]={"SPECIFICATTACK","OPERATE","SETFROMEXIT","GIVE","INCIDENTALS","BUYSELLINIT","BUYSELLSCREEN"};
    for (int i=0;i<7;++i) CHECK(vm.events[i+6].kind==RVN_SCRIPT_EV_COMMAND && !strcmp(vm.events[i+6].key,commands[i]));
    CHECK(vm.events[13].kind==RVN_SCRIPT_EV_TOGGLE && !strcmp(vm.events[13].key,"PARENTRUE") && vm.events[13].value==1);
    CHECK(strstr(vm.events[6].text,"slash") != NULL && !strcmp(vm.events[10].text,"off"));
    CHECK(vm.state==RVN_SCRIPT_VM_WAIT_RESPONSE && vm.control_enabled==1);
    rvn_script_vm_free(&vm); rvn_script_bank_free(&bank); return EXIT_SUCCESS;
}

static int mount_owner(struct rvn_vfs *v, const char *root, const char *name)
{
    char path[4096]; int n = snprintf(path, sizeof path, "%s/%s", root, name);
    return n >= 0 && (size_t)n < sizeof path && rvn_vfs_mount_zip(v, path) == RVN_VFS_OK;
}

static int test_retail_chars_and_worlds(const char *root)
{
    struct rvn_vfs v, mod; struct rvn_char_catalog cat; struct rvn_combat_rules rules;
    struct rvn_combatant npc; struct rvn_world world;
    const char *names[] = {"Skeleton", "Pale Ogrok", "Jong", "Widowett"};
    const unsigned masks[] = {RVN_WM_SWORD, RVN_WM_BLUDGEON, RVN_WM_STAFF, RVN_WM_BOW};
    unsigned retreat=0, attack=0, magic=0, face=0, ai=0, invisible=0;
    rvn_vfs_init(&v); rvn_vfs_init(&mod); rvn_char_catalog_init(&cat);
    CHECK(mount_owner(&v,root,"imagery.rvi") && mount_owner(&v,root,"resources.rvr"));
    CHECK(rvn_combat_rules_load_vfs(&v,"rules.def",&rules)==0);
    CHECK(rvn_char_catalog_load_vfs(&v,"char.def",&cat)==0 && cat.char_count==60);
    for (size_t i=0; i<4; ++i) {
        CHECK(rvn_char_catalog_find(&cat,names[i]));
        rvn_combatant_init(&npc,&rules,&cat,names[i],1,0);
        CHECK((npc.weapon_mask & masks[i]) != 0);
    }
    for (uint32_t i=0; i<cat.char_count; ++i) {
        const struct rvn_char_def *c=&cat.chars[i];
        CHECK(c->combat_range_exit >= c->combat_range);
        retreat += c->retreat_at_hp > 0 && c->retreat_for_ticks > 0;
        attack += c->attack_freq_max > 0; magic += c->magic_freq_max > 0;
    }
    CHECK(retreat && attack && magic);
    const struct rvn_char_def *p=rvn_char_catalog_find(&cat,"Pale Ogrok"), *vash=rvn_char_catalog_find(&cat,"Vashar");
    const struct rvn_char_def *o=rvn_char_catalog_find(&cat,"Ogrok"), *iss=rvn_char_catalog_find(&cat,"Issathi");
    CHECK(p && vash && o && iss);
    CHECK(rvn_char_is_hostile(p,vash,0)==1 && rvn_char_is_hostile(o,iss,0)==1);
    const struct rvn_char_def *jong = rvn_char_catalog_find(&cat, "Jong");
    const char *ogrok_chain[] = {"jumpchop1", "jumpchop2"};
    const char *jong_chain[] = {"comboc1", "comboc2", "comboc3", "comboc4", "comboc5"};
    CHECK(jong != NULL);
    const struct rvn_char_attack *chained = find_attack(&cat, o, ogrok_chain[1]);
    CHECK(chained && !strcmp(chained->chain_name, ogrok_chain[0]));
    for (size_t i = 1; i < 5; ++i) {
        chained = find_attack(&cat, jong, jong_chain[i]);
        CHECK(chained && !strcmp(chained->chain_name, jong_chain[i - 1]));
    }
    CHECK(check_auto_chain(&cat, &rules, "Ogrok", ogrok_chain, 2) == EXIT_SUCCESS);
    CHECK(check_auto_chain(&cat, &rules, "Jong", jong_chain, 5) == EXIT_SUCCESS);
    CHECK(mount_owner(&mod,root,"Modules/Ahkuilon.rvm"));
    for (int level=2; level>=0; level-=2) {
        rvn_world_init(&world); CHECK(rvn_world_load_vfs(&mod,level,&world)==RVN_WORLD_OK);
        for (uint32_t i=0; i<world.entity_count; ++i) {
            const struct rvn_world_entity *e=&world.entities[i];
            face += e->has_face_state != 0;
            if ((!strcmp(e->name,"SardokR") || !strcmp(e->name,"JONG1") || !strcmp(e->name,"CHIEF1")) && (e->flags & RVN_OF_AI)) ++ai;
            if ((!strcmp(e->name,"GUSDUMMY") || !strcmp(e->name,"sardok9")) && (e->flags & RVN_OF_INVISIBLE)) ++invisible;
        }
        rvn_world_free(&world);
    }
    CHECK(face && ai && invisible);
    rvn_char_catalog_free(&cat); rvn_vfs_destroy(&mod); rvn_vfs_destroy(&v);
    return EXIT_SUCCESS;
}

static int test_retail_scripts(const char *root)
{
    struct rvn_vfs mod,res,img; struct rvn_campaign camp; struct rvn_script_vm vm;
    rvn_vfs_init(&mod); rvn_vfs_init(&res); rvn_vfs_init(&img);
    CHECK(mount_owner(&mod,root,"Modules/Ahkuilon.rvm"));
    CHECK(mount_owner(&res,root,"resources.rvr")); CHECK(mount_owner(&img,root,"imagery.rvi"));
    rvn_campaign_init(&camp,"Ahkuilon",1);
    CHECK(rvn_campaign_load_vfs(&camp,&mod,&res,&img,NULL)==RVN_CAMPAIGN_OK);
    CHECK(camp.scripts.doc_count==11 && camp.scripts.data_init_count>0);
    int docs[4]; const char *names[]={"keep","forest","town","master"};
    for (int i=0; i<4; ++i) { docs[i]=rvn_script_bank_find_doc(&camp.scripts,names[i]); CHECK(docs[i]>=0); }
    for (int i=0; i<15; ++i) {
        char name[32]; snprintf(name,sizeof name,"TownTel%d",i);
        CHECK(rvn_script_bank_find_trigger_doc(&camp.scripts,docs[3],RVN_SCRIPT_TRIG_ACTIVATE,name,0,NULL));
    }
    rvn_campaign_sync_always_doc_filtered(&camp,docs[0],NULL,NULL);
    CHECK(camp.always_count>0 && camp.always_count<=RVN_CAMPAIGN_MAX_ALWAYS);
    rvn_script_vm_init(&vm,&camp.scripts); CHECK(rvn_script_vm_apply_bank_defaults(&vm)==RVN_SCRIPT_OK);
    for (int d=0; d<4; ++d) {
        unsigned count=0;
        for (size_t i=0; i<camp.scripts.trigger_count && count<5; ++i) {
            const struct rvn_script_trigger *t=&camp.scripts.triggers[i];
            if (t->doc_index!=(uint32_t)docs[d]) continue;
            CHECK(rvn_script_vm_start(&vm,t)==RVN_SCRIPT_OK);
            for (int tick=0; tick<2; ++tick) {
                rvn_script_vm_clear_events(&vm); (void)rvn_script_vm_step(&vm,&query);
                CHECK(vm.state!=RVN_SCRIPT_VM_FAULT);
            }
            ++count;
        }
        CHECK(count>0);
    }
    rvn_script_vm_free(&vm); rvn_campaign_free(&camp);
    rvn_vfs_destroy(&mod); rvn_vfs_destroy(&res); rvn_vfs_destroy(&img);
    return EXIT_SUCCESS;
}
static int test_combat_buttons_and_rpg_apis(void)
{
    struct rvn_char_def def = {.name = "Locke", .attack_count = 4};
    struct rvn_char_attack attacks[4] = {
        {.anim_name = "thrust", .button = 1, .weapon_mask = RVN_WM_HAND},
        {.anim_name = "swing", .button = 2, .weapon_mask = RVN_WM_HAND},
        {.anim_name = "chop", .button = 3, .weapon_mask = RVN_WM_HAND},
        {.anim_name = "special", .button = 4, .weapon_mask = RVN_WM_HAND, .flags = RVN_CA_SPECIAL}
    };
    struct rvn_char_catalog cat = {.chars = &def, .char_count = 1,
                                   .attacks = attacks, .attack_count = 4};
    struct rvn_combat_rules rules;
    struct rvn_combatant player;
    rvn_combat_rules_defaults(&rules);
    rvn_combatant_init(&player, &rules, &cat, "Locke", 1, 1);
    for (int i = 0; i < 4; ++i) {
        player.state = RVN_COMBAT_IDLE;
        CHECK(rvn_combat_start_attack(&player, &cat, (uint8_t)(i + 1), 48) == 0);
        CHECK(player.active_attack == (uint32_t)i && !strcmp(player.anim_state, attacks[i].anim_name));
    }
    player.state = RVN_COMBAT_IDLE;
    CHECK(rvn_combat_start_block(&player, &cat, NULL) == 0 && player.state == RVN_COMBAT_BLOCK);

    struct rvn_hud_sidepane sp = {0};
    struct rvn_hud_hit hit;
    const struct { int x, y, slot; } equipment_hits[] = {
        {583, 6, 8}, {596, 55, 2}, {596, 199, 10}, {456, 103, 3},
        {596, 103, 4}, {526, 29, 0}, {456, 199, 9}, {456, 55, 1},
        {469, 6, 7}, {456, 151, 5}, {596, 151, 6}
    };
    for (size_t i = 0; i < sizeof equipment_hits / sizeof equipment_hits[0]; ++i) {
        CHECK(rvn_hud_art_hud_hit(640, 480, &sp, equipment_hits[i].x, equipment_hits[i].y, &hit));
        CHECK(hit.kind == RVN_HUD_HIT_EQUIP_SLOT && hit.index == equipment_hits[i].slot);
    }
    for (int i = 0; i < 5; ++i) {
        CHECK(rvn_hud_art_hud_hit(640, 480, &sp, 425, 176 + 152 - i * 38 + 10, &hit));
        CHECK(hit.kind == RVN_HUD_HIT_TAB && hit.index == i);
    }
    for (int i = 0; i < 4; ++i) {
        CHECK(rvn_hud_art_hud_hit(640, 480, &sp, 20 + i * 50, 445, &hit));
        CHECK(hit.kind == RVN_HUD_HIT_ORB && hit.index == i);
    }
    sp.active_tab = 1; sp.stat_page = 0;
    CHECK(rvn_hud_art_hud_hit(640, 480, &sp, 490, 125, &hit) && hit.kind == RVN_HUD_HIT_STAT_TRAIN && hit.index == 0);
    sp.active_tab = 2;
    for (int i = 0; i < 12; ++i) {
        CHECK(rvn_hud_art_hud_hit(640, 480, &sp, 475 + (i % 4) * 42, 237 + (i / 4) * 19, &hit));
        CHECK(hit.kind == RVN_HUD_HIT_TALISMAN_ADD && hit.index == i);
    }
    CHECK(!rvn_hud_art_hud_hit(640, 480, &sp, 100, 100, &hit));
    uint8_t pixels[640 * 480 * 4] = {0};
    struct rvn_frame fb = {.w = 640, .h = 480, .px = pixels};
    CHECK(rvn_hud_art_draw_death(NULL, &fb, NULL, 1) == 0);
    int nonzero = 0;
    for (size_t i = 0; i < sizeof pixels; ++i) nonzero |= pixels[i];
    CHECK(nonzero);
    for (int i = 0; i < 3; ++i) CHECK(rvn_hud_art_death_hit(640, 480, 320, 344 + i * 36) == i);
    CHECK(rvn_hud_art_death_hit(640, 480, 100, 100) == -1);

    struct rvn_item_def items[] = {
        {.name = "tonic", .item_class = RVN_ITEM_POTION, .type_id = 1, .stack_limit = 10, .heal_hp = 10},
        {.name = "coat", .item_class = RVN_ITEM_ARMOR, .type_id = 2, .stack_limit = 1, .eq_slot = 4, .protection = 3},
        {.name = "key", .item_class = RVN_ITEM_KEY, .type_id = 3, .stack_limit = 10}
    };
    struct rvn_item_catalog itemcat = {.items = items, .count = 3, .cap = 3};
    struct rvn_inventory inv;
    struct rvn_char_sheet sheet = {.stat_points = 1, .skill_points = 1};
    struct rvn_class_rules cls = {0};
    struct rvn_container box = {.locked = true, .required_key_type = 3,
                                .items = {{1, 1}}, .count = 1};
    rvn_inv_init(&inv, 0);
    player.state = RVN_COMBAT_IDLE; player.hp = 5; player.max_hp = 20;
    CHECK(rvn_inv_add(&inv, &itemcat, 1, 1) == 0);
    CHECK(rvn_inv_use_consumable(&inv, &itemcat, 1, &sheet, &player) == 0 && player.hp == 15);
    CHECK(rvn_inv_add(&inv, &itemcat, 2, 1) == 0);
    CHECK(rvn_inv_equip(&inv, &itemcat, 2, &sheet, &cls, &player) == 0 && inv.equipped_valid[4]);
    CHECK(rvn_inv_unequip(&inv, &itemcat, 4, &player) == 0 && !inv.equipped_valid[4]);
    CHECK(rvn_inv_add(&inv, &itemcat, 3, 1) == 0);
    CHECK(rvn_container_unlock(&box, &inv, &itemcat, &sheet) == 0 && !box.locked);
    CHECK(rvn_container_take(&box, &inv, &itemcat, 1, 1) == 0 && box.count == 0);
    CHECK(rvn_char_sheet_spend_stat(&sheet, 0, 1) == 0 && sheet.stats[0] == 1 && sheet.stat_points == 0);
    CHECK(rvn_char_sheet_spend_skill(&sheet, 0, 1) == 0 && sheet.skills[0] == 1 && sheet.skill_points == 0);
    return EXIT_SUCCESS;
}

static int test_parity_combat_spells_settings_sav_hud(void)
{
    const char *base = getenv("TMPDIR");
    if (!base || !*base) base = "/tmp";
    size_t dir_size = strlen(base) + sizeof("/rvn-parity-XXXXXX");
    char *tmpdir = malloc(dir_size);
    if (!tmpdir) return EXIT_FAILURE;
    snprintf(tmpdir, dir_size, "%s/rvn-parity-XXXXXX", base);
    if (!mkdtemp(tmpdir)) { free(tmpdir); return EXIT_FAILURE; }
    size_t path_size = dir_size + 32u;
    char *ini = malloc(path_size), *save = malloc(path_size), *bak = malloc(path_size);
    if (!ini || !save || !bak) {
        free(ini); free(save); free(bak); rmdir(tmpdir); free(tmpdir);
        return EXIT_FAILURE;
    }
    snprintf(ini, path_size, "%s/settings.ini", tmpdir);
    snprintf(save, path_size, "%s/parity.sav", tmpdir);
    snprintf(bak, path_size, "%s/parity.sav.bak", tmpdir);
    struct rvn_script_vm vm, restored;
    struct rvn_sav sav = {0}, loaded = {0};
    struct rvn_settings settings = {0}, readback;
    struct rvn_combat_rules rules;
    struct rvn_char_def defs[2] = {{.name="Fighter", .groups="beast", .enemies="player"},
                                   {.name="Target", .groups="player"}};
    struct rvn_char_attack attack = {.anim_name="hit", .button=1, .weapon_mask=RVN_WM_HAND,
                                    .impact_tick=1, .hit_max_range=130};
    struct rvn_char_catalog cat = {.chars=defs, .char_count=2, .attacks=&attack, .attack_count=1};
    struct rvn_combatant actors[2];
    struct rvn_spell_def spells[4] = {{.name="Invisibility"}, {.name="Shield"}, {.name="Light"}, {.name="Paralyze"}};
    struct rvn_spell_variant variants[4] = {{.spell_idx=0}, {.spell_idx=1}, {.spell_idx=2}, {.spell_idx=3}};
    struct rvn_spell_catalog spellcat = {.spells=spells, .spell_count=4, .variants=variants, .variant_count=4};
    struct rvn_hud_sidepane sp = {.active_tab=3};
    struct rvn_hud_hit hit;
    uint8_t pixels[32 * 32 * 4];
    struct rvn_frame fb = {.w=32, .h=32, .px=pixels};
    int32_t damage[5], value;
    int result = EXIT_FAILURE;
#define PARITY_CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); goto cleanup; } } while (0)
    rvn_script_vm_init(&vm, NULL);
    rvn_script_vm_init(&restored, NULL);
    rvn_combat_rules_defaults(&rules);
    defs[0].attack_count = 1;
    for (int i = 0; i < 5; ++i) {
        rvn_combatant_init(&actors[0], &rules, &cat, "Fighter", 1, 1);
        rvn_combatant_init(&actors[1], &rules, &cat, "Target", 1, 0);
        actors[0].facing = RVN_FACE_S; actors[1].y = 16;
        actors[1].facing = i == 0 ? RVN_FACE_N : RVN_FACE_S;
        actors[0].weapon_damage = 40; actors[0].attack_mod = 10000;
        actors[1].hp = actors[1].max_hp = 1000;
        if (i == 1) actors[0].stealth_bonus = 10;
        if (i == 2) actors[0].invis_ticks = 20;
        if (i == 3) actors[0].weapon_mask = RVN_WM_KNIFE;
        if (i == 4) { actors[1].facing = RVN_FACE_N; actors[1].shield_ticks = 20; }
        PARITY_CHECK(rvn_combat_start_named_attack(&actors[0], &cat, "hit") == 0);
        rvn_combat_step(actors, 2, &rules, &cat, NULL, 0);
        damage[i] = 1000 - actors[1].hp;
        PARITY_CHECK(damage[i] > 0 && actors[0].invis_ticks == 0);
    }
    PARITY_CHECK(damage[1] > damage[0] && damage[2] == 2 * damage[0] &&
                 damage[3] == 2 * damage[0] && damage[4] < damage[0]);
    int front_hits = 0, rear_hits = 0;
    rules.tohit_center = 70; rules.tohit_face = 0; rules.tohit_block = 60;
    for (unsigned seed = 1; seed <= 128; ++seed) for (int rear = 0; rear < 2; ++rear) {
        struct rvn_rng rng;
        rvn_rng_seed(&rng, seed);
        rvn_combatant_init(&actors[0], &rules, &cat, "Fighter", 1, 1);
        rvn_combatant_init(&actors[1], &rules, &cat, "Target", 1, 0);
        actors[0].facing=RVN_FACE_S; actors[1].y=16;
        actors[1].facing=rear ? RVN_FACE_S : RVN_FACE_N;
        actors[1].hp=actors[1].max_hp=1000;
        PARITY_CHECK(rvn_combat_start_block(&actors[1], &cat, NULL) == 0);
        actors[1].hold_block=1;
        PARITY_CHECK(rvn_combat_start_named_attack(&actors[0], &cat, "hit") == 0);
        rvn_combat_step(actors, 2, &rules, &cat, &rng, 0);
        if (rear) rear_hits += actors[1].hp < 1000;
        else front_hits += actors[1].hp < 1000;
    }
    PARITY_CHECK(rear_hits > front_hits);
    rvn_combat_rules_defaults(&rules);
    rvn_combatant_init(&actors[0], &rules, &cat, "Fighter", 1, 1);
    rvn_combatant_init(&actors[1], &rules, &cat, "Target", 1, 0);
    actors[0].facing=RVN_FACE_S; actors[1].y=16; actors[0].weapon_damage=100;
    actors[0].attack_mod=10000; actors[1].hp=actors[1].max_hp=10;
    PARITY_CHECK(rvn_combat_start_named_attack(&actors[0], &cat, "hit") == 0);
    rvn_combat_step(actors, 2, &rules, &cat, NULL, 0);
    PARITY_CHECK(actors[1].hp == 0 && actors[1].last_hit_fatal);
    rvn_combatant_init(&actors[0], &rules, &cat, "Fighter", 1, 1);
    PARITY_CHECK(rvn_combat_start_block(&actors[0], &cat, NULL) == 0);
    actors[0].hold_block=1; actors[0].stamina=20; actors[0].facing=RVN_FACE_E;
    for (int i=0; i<10; ++i) rvn_combat_step(actors, 1, &rules, &cat, NULL, 0);
    PARITY_CHECK(actors[0].stamina == 19 && actors[0].facing == RVN_FACE_E && actors[0].state == RVN_COMBAT_BLOCK);
    for (uint32_t i=0; i<3; ++i)
        PARITY_CHECK(rvn_spell_cast(&actors[0], NULL, &actors[0], NULL, &spellcat, i, &cat, NULL, NULL) == 0);
    PARITY_CHECK(actors[0].invis_ticks == 300 && actors[0].shield_ticks == 450 && actors[0].light_ticks == 900);
    rvn_combatant_init(&actors[1], &rules, &cat, "Target", 1, 0);
    PARITY_CHECK(rvn_spell_cast(&actors[0], NULL, &actors[1], NULL, &spellcat, 3, &cat, NULL, NULL) == 0);
    PARITY_CHECK(actors[1].paralyze_ticks > 0 && actors[1].iced_ticks == 0);
    PARITY_CHECK(rvn_combat_start_attack_rng(&actors[1], &cat, 1, 16, NULL) == -1);
    PARITY_CHECK(rvn_combat_start_named_attack(&actors[1], &cat, "hit") == -1);
    PARITY_CHECK(rvn_combat_start_block(&actors[1], &cat, NULL) == -1);
    rvn_combatant_init(&actors[0], &rules, &cat, "Fighter", 1, 1);
    rvn_combatant_init(&actors[1], &rules, &cat, "Target", 1, 0);
    actors[0].facing = RVN_FACE_S; actors[1].y = 16;
    actors[0].attack_mod = 10000; actors[1].hp = actors[1].max_hp = 1000;
    PARITY_CHECK(rvn_combat_start_named_attack(&actors[0], &cat, "hit") == 0);
    actors[0].paralyze_ticks = 1;
    rvn_combat_step(actors, 2, &rules, &cat, NULL, 0);
    PARITY_CHECK(actors[0].paralyze_ticks == 0 && actors[0].state == RVN_COMBAT_WINDUP &&
                 actors[0].state_tick == 0 && actors[1].hp == 1000);
    PARITY_CHECK(rvn_settings_set(&settings, "video", "width", "640") == 0);
    PARITY_CHECK(rvn_settings_set(&settings, "audio", "enabled", "true") == 0);
    PARITY_CHECK(rvn_settings_save(ini, &settings) == 0 && rvn_settings_load(ini, &readback, NULL, 0) == 0);
    PARITY_CHECK(rvn_settings_geti(&readback, "video", "width", 0) == 640 && rvn_settings_getb(&readback, "audio", "enabled", 0));
    sav.version=RVN_SAVE_VERSION; strcpy(sav.module_name, "ahkuilon");
    PARITY_CHECK(rvn_script_vm_set_var(&vm, "parity", 12345) == RVN_SCRIPT_OK);
    PARITY_CHECK(rvn_script_vm_export_sav(&vm, &sav) == RVN_SCRIPT_OK);
    PARITY_CHECK(rvn_persist_sav_save_file(save, &sav) == RVN_PERSIST_OK);
    PARITY_CHECK(rvn_persist_sav_load_file(save, &loaded) == RVN_PERSIST_OK);
    PARITY_CHECK(rvn_script_vm_import_sav(&restored, &loaded) == RVN_SCRIPT_OK);
    PARITY_CHECK(rvn_script_vm_get_var(&restored, "parity", &value) && value == 12345);
    PARITY_CHECK(rvn_hud_art_hud_hit(640, 480, &sp, 595, 260, &hit) && hit.kind == RVN_HUD_HIT_MAP_ZOOM_IN);
    PARITY_CHECK(rvn_hud_art_hud_hit(640, 480, &sp, 615, 260, &hit) && hit.kind == RVN_HUD_HIT_MAP_ZOOM_OUT);
    for (int i=0; i<6; ++i) {
        int nonzero=0; memset(pixels, 0, sizeof pixels);
        rvn_hud_art_draw_cursor(NULL, &fb, 4, 4, (enum rvn_cursor_kind)i);
        for (size_t j=0; j<sizeof pixels; ++j) nonzero |= pixels[j];
        PARITY_CHECK(nonzero);
    }
    result = EXIT_SUCCESS;
cleanup:
    unlink(ini); unlink(save); unlink(bak);
    rmdir(tmpdir);
    free(ini); free(save); free(bak); free(tmpdir);
    rvn_sav_free(&sav); rvn_sav_free(&loaded);
    rvn_script_vm_free(&vm); rvn_script_vm_free(&restored);
#undef PARITY_CHECK
    return result;
}

static int test_retail_sidepane_death_and_menus(const char *root)
{
    struct rvn_vfs res, imagery;
    struct rvn_hud_art *art = NULL;
    struct rvn_actor3d_cache *actor = NULL;
    struct rvn_item_catalog items = {0};
    struct rvn_inventory inv;
    struct rvn_walkmap walkmap;
    uint8_t fog[128 * 128 / 8];
    uint8_t *gear = NULL;
    struct rvn_frame fb = {0};
    uint8_t *tabs[5] = {NULL};
    int result = EXIT_FAILURE;
    const size_t bytes = 640u * 480u * 4u;
#define RETAIL_CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); goto cleanup; } } while (0)
    rvn_vfs_init(&res);
    rvn_vfs_init(&imagery);
    rvn_walkmap_init(&walkmap);
    RETAIL_CHECK(mount_owner(&res, root, "resources.rvr"));
    RETAIL_CHECK(mount_owner(&imagery, root, "imagery.rvi"));
    RETAIL_CHECK(rvn_item_catalog_load_vfs(&items, &imagery) == 0);
    actor = rvn_actor3d_cache_create(&imagery);
    RETAIL_CHECK(actor);
    const struct rvn_item_def *weapon = NULL;
    for (size_t i = 0; i < items.count; ++i) {
        const struct rvn_item_def *item = &items.items[i];
        size_t n = strlen(item->imagery);
        if (item->item_class == RVN_ITEM_WEAPON && n >= 4 &&
            !strcasecmp(item->imagery + n - 4, ".i3d") &&
            rvn_actor3d_has_model(actor, item->imagery) == 1) { weapon = item; break; }
    }
    RETAIL_CHECK(weapon);
    rvn_inv_init(&inv, 0);
    RETAIL_CHECK(rvn_inv_add(&inv, &items, weapon->type_id, 1) == 0);
    gear = calloc(128u * 224u, 4u);
    RETAIL_CHECK(gear);
    RETAIL_CHECK(rvn_actor3d_render_rgba_gear(actor, "Imagery/Chars/locke.i3d", "stand",
                 1.5f, 3.14159265f, 1.62f, 1, 0, weapon->imagery, 1, 180, 90, 60,
                 gear, 128, 224, 64, 202) == 1);
    RETAIL_CHECK(rvn_actor3d_render_rgba_gear(actor, "Imagery/Chars/locke.i3d", "stand",
                 1.5f, 3.14159265f, 1.62f, 0, 0, weapon->imagery, 1, 180, 90, 60,
                 gear, 128, 224, 64, 202) == 1);
    int gear_pixels = 0;
    for (size_t i = 0; i < 128u * 224u * 4u; ++i) gear_pixels |= gear[i];
    RETAIL_CHECK(gear_pixels);
    art = rvn_hud_art_create();
    RETAIL_CHECK(art && rvn_hud_art_load_vfs(art, &res) == 0);
    RETAIL_CHECK(rvn_frame_alloc(&fb, 640, 480) == 0);
    memset(fog, 0xaa, sizeof fog);
    struct rvn_hud_sidepane sp = {.orb_icon_idx = {0, 1, 2, 3}, .imagery_vfs=&imagery,
        .inv=&inv, .items=&items, .hover_x=470, .hover_y=350, .drag_active=1,
        .drag_type_id=weapon->type_id, .owned_runes_mask=0x3f, .map_fog_bits=fog,
        .map_zoom=1, .walkmap=&walkmap, .equip_weapon_path=weapon->imagery,
        .has_armor_tint=1, .armor_tint_r=180, .armor_tint_g=90, .armor_tint_b=60};
    struct rvn_ui_hud_state hud = {.gold = 1234, .sidepane = &sp};
    for (int tab = 0; tab < 5; ++tab) {
        sp.active_tab = (uint8_t)tab;
        for (int page = 0; page <= (tab == 1); ++page) {
            sp.stat_page = (uint8_t)page;
            memset(fb.px, 0, bytes);
            RETAIL_CHECK(rvn_hud_art_draw_hud(art, &fb, NULL, &hud, actor, NULL, NULL, 0, NULL, NULL, NULL) == 0);
            int nonzero = 0;
            for (size_t i = 0; i < bytes; ++i) nonzero |= fb.px[i];
            RETAIL_CHECK(nonzero);
            if (page == 0) {
                tabs[tab] = malloc(bytes);
                RETAIL_CHECK(tabs[tab]);
                memcpy(tabs[tab], fb.px, bytes);
                for (int prev = 0; prev < tab; ++prev) RETAIL_CHECK(memcmp(tabs[prev], tabs[tab], bytes) != 0);
            }
        }
    }
    sp.active_tab = 0; sp.drag_active = 0;
    memset(fb.px, 0, bytes);
    RETAIL_CHECK(rvn_hud_art_draw_hud(art, &fb, NULL, &hud, actor, NULL, NULL, 0, NULL, NULL, NULL) == 0);
    int hover_pixels = 0;
    for (size_t i = 0; i < bytes; ++i) hover_pixels |= fb.px[i];
    RETAIL_CHECK(hover_pixels);
    memset(fb.px, 0, bytes);
    RETAIL_CHECK(rvn_hud_art_draw_death(art, &fb, NULL, 0) == 0);
    int nonzero = 0;
    for (size_t i = 0; i < bytes; ++i) nonzero |= fb.px[i];
    RETAIL_CHECK(nonzero);
    struct rvn_screen_mgr scr;
    rvn_screen_init(&scr, 640, 480);
    const enum rvn_screen_id screens[] = {RVN_SCREEN_PAUSE, RVN_SCREEN_LOAD_SAVE, RVN_SCREEN_LOAD_SAVE, RVN_SCREEN_OPTIONS};
    for (int i = 0; i < 4; ++i) {
        RETAIL_CHECK(rvn_screen_replace(&scr, screens[i]) == 0);
        scr.save_mode = (i == 1);
        RETAIL_CHECK(rvn_hud_art_draw_screen(art, &fb, &scr, NULL) == 0);
    }
    result = EXIT_SUCCESS;
cleanup:
    for (int i = 0; i < 5; ++i) free(tabs[i]);
    free(gear);
    rvn_frame_free(&fb);
    rvn_hud_art_destroy(art);
    rvn_actor3d_cache_destroy(actor);
    rvn_item_catalog_free(&items);
    rvn_walkmap_free(&walkmap);
    rvn_vfs_destroy(&imagery);
    rvn_vfs_destroy(&res);
#undef RETAIL_CHECK
    return result;
}

static int test_campaign_snapshot_effects(void)
{
    struct rvn_campaign c;
    struct rvn_persist_snapshot snap;
    rvn_campaign_init(&c, "synthetic", 1);
    rvn_persist_snapshot_init(&snap);
    c.items.items = malloc(sizeof *c.items.items);
    CHECK(c.items.items != NULL);
    c.items.count = c.items.cap = 1;
    c.items.items[0] = (struct rvn_item_def){.item_class = RVN_ITEM_ARMOR,
        .type_id = 2, .eq_slot = 4, .stealth = 7, .protection = 3};
    c.inv.equipped_valid[4] = 1;
    c.inv.equipped[4] = (struct rvn_item_stack){2, 1};
    rvn_inv_sync_equipment(&c.inv, &c.items, &c.hero);
    c.hero.invis_ticks = 11; c.hero.shield_ticks = 12; c.hero.light_ticks = 13;
    c.hero.paralyze_ticks = 14; c.hero.iced_ticks = 15;
    CHECK(rvn_script_vm_set_var(&c.vm, "ordinary", 42) == RVN_SCRIPT_OK);
    uint64_t digest = rvn_campaign_digest(&c);
    CHECK(rvn_campaign_to_snapshot(&c, &snap) == RVN_CAMPAIGN_OK);
    c.hero.invis_ticks = c.hero.shield_ticks = c.hero.light_ticks = 0;
    c.hero.paralyze_ticks = c.hero.iced_ticks = 0;
    c.hero.hold_block = 1;
    CHECK(rvn_campaign_from_snapshot(&c, &snap) == RVN_CAMPAIGN_OK);
    CHECK(c.hero.invis_ticks == 11 && c.hero.shield_ticks == 12 && c.hero.light_ticks == 13);
    CHECK(c.hero.paralyze_ticks == 14 && c.hero.iced_ticks == 15 && !c.hero.hold_block);
    CHECK(c.inv.applied_stealth == 7 && c.hero.stealth_bonus == 7);
    CHECK(rvn_campaign_digest(&c) == digest);
    rvn_persist_snapshot_free(&snap);
    rvn_campaign_free(&c);
    return EXIT_SUCCESS;
}

int main(int argc, char **argv)
{
    const char *owner_dir = (argc > 1 && argv[1][0]) ? argv[1] : getenv("RVN_OWNER_DIR");
    CHECK(test_ai_can_see_and_hear()==EXIT_SUCCESS);
    CHECK(test_ai_freq_and_flank()==EXIT_SUCCESS);
    CHECK(test_combat_multiword_and_weapontype()==EXIT_SUCCESS);
    CHECK(test_combat_retail_attack_rules()==EXIT_SUCCESS);
    CHECK(test_script_parity_synthetic()==EXIT_SUCCESS);
    CHECK(test_campaign_snapshot_effects()==EXIT_SUCCESS);
    CHECK(test_combat_buttons_and_rpg_apis()==EXIT_SUCCESS);
    CHECK(test_parity_combat_spells_settings_sav_hud()==EXIT_SUCCESS);
    if (owner_dir && owner_dir[0]) { CHECK(test_retail_chars_and_worlds(owner_dir)==EXIT_SUCCESS); CHECK(test_retail_scripts(owner_dir)==EXIT_SUCCESS); CHECK(test_retail_sidepane_death_and_menus(owner_dir)==EXIT_SUCCESS); puts("ai_script_parity: ok (retail verified)"); return EXIT_SUCCESS; }
    puts("ai_script_parity: ok (retail skipped)"); return EXIT_SUCCESS;
}
