#include "sim/script.h"
#include "fmt/save.h"
#include "vfs/vfs.h"
#include "core/core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(EXIT_FAILURE); } } while (0)
struct test_ctx { int key_count; int32_t locked; };
static int mock_item_amount(void *user, const char *actor, const char *item_name) {
    (void)actor;
    return strcmp(item_name, "Key") == 0 ? ((struct test_ctx *)user)->key_count : 0;
}
static int mock_actor_stat(void *user, const char *actor, const char *stat_name, int32_t *out_val) {
    (void)actor;
    if (strcmp(stat_name, "locked") != 0) return 0;
    *out_val = ((struct test_ctx *)user)->locked;
    return 1;
}
static void test_cube_fade_and_budget(void) {
    static const char cube[] = "CUBE player 200,200,100 100,100,0\n"
        "BEGIN\nCONTROL OFF\nFADESCREENOUT\nWAIT SCREENFADE\n"
        "player . POS 320, 480, 12\nFADESCREENIN\nWAIT SCREENFADE\nCONTROL ON\nEND\n";
    static const char bad[] = "CUBE player 100,100,0 invalid\nBEGIN\nEND\n";
    static const char loop[] = "ALWAYS\nBEGIN\n:Loop\nSET x = 1\nJUMP Loop\nEND\n";
    struct rvn_script_bank bank; struct rvn_script_vm vm;
    struct rvn_script_query_ctx query = {.user = &(struct test_ctx){1, 0},
        .get_item_amount = mock_item_amount, .get_actor_stat = mock_actor_stat};
    rvn_script_bank_init(&bank);
    CHECK(rvn_script_bank_add_bytes(&bank, "cube.s", (const uint8_t *)cube, sizeof cube - 1) == RVN_SCRIPT_OK);
    const struct rvn_script_trigger *trigger = rvn_script_bank_find_cube(&bank, "player", 150, 150, 50, 0, NULL);
    CHECK(trigger && rvn_script_bank_find_cube(&bank, "player", 100, 100, 0, 0, NULL) == trigger);
    CHECK(rvn_script_bank_find_cube(&bank, "player", 200, 200, 100, 0, NULL) == trigger);
    CHECK(!rvn_script_bank_find_cube(&bank, "player", 201, 150, 50, 0, NULL));
    const size_t docs = bank.doc_count, triggers = bank.trigger_count;
    CHECK(rvn_script_bank_add_bytes(&bank, "bad.s", (const uint8_t *)bad, sizeof bad - 1) == RVN_SCRIPT_ERR_PARSE);
    CHECK(bank.doc_count == docs && bank.trigger_count == triggers);
    rvn_script_vm_init(&vm, &bank);
    trigger = rvn_script_bank_find_cube(&bank, "player", 150, 150, 50, 0, NULL);
    CHECK(trigger && rvn_script_vm_start(&vm, trigger) == RVN_SCRIPT_OK);
    for (int tick = 0; tick <= 16; ++tick) {
        rvn_script_vm_clear_events(&vm);
        CHECK(rvn_script_vm_step(&vm, &query) == RVN_SCRIPT_OK);
        if (tick == 0) { CHECK(vm.control_enabled == 0); CHECK(vm.fade_alpha == 0 && vm.state == RVN_SCRIPT_VM_WAIT_FADE); }
        size_t positions = 0;
        for (size_t i = 0; i < vm.event_count; ++i) {
            const struct rvn_script_event *event = &vm.events[i];
            if (event->kind != RVN_SCRIPT_EV_POS) continue;
            CHECK(event->x == 320 && event->y == 480 && event->z == 12);
            ++positions;
        }
        CHECK(positions == (size_t)(tick == 16));
    }
    CHECK(vm.fade_alpha == 255);
    for (int i = 0; i < 16; ++i) CHECK(rvn_script_vm_step(&vm, &query) == RVN_SCRIPT_OK);
    CHECK(vm.fade_alpha == 0 && vm.control_enabled == 1 && vm.state == RVN_SCRIPT_VM_DONE);
    rvn_script_vm_free(&vm); rvn_script_bank_free(&bank); rvn_script_bank_init(&bank);
    CHECK(rvn_script_bank_add_bytes(&bank, "loop.s", (const uint8_t *)loop, sizeof loop - 1) == RVN_SCRIPT_OK);
    rvn_script_vm_init(&vm, &bank);
    trigger = rvn_script_bank_find_trigger(&bank, RVN_SCRIPT_TRIG_ALWAYS, NULL, 0, NULL);
    CHECK(trigger && rvn_script_vm_start(&vm, trigger) == RVN_SCRIPT_OK);
    CHECK(rvn_script_vm_step(&vm, &query) == RVN_SCRIPT_ERR_BUDGET && vm.state == RVN_SCRIPT_VM_FAULT);
    rvn_script_vm_free(&vm); rvn_script_bank_free(&bank);
}
static void test_dialogue_sav_and_replay(void)
{
    static const char script[] =
        "OBJECT \"Gatekeeper\"\nBEGIN\nDIALOG\nBEGIN\n"
        "IF THIS . STAT locked = 0\nBEGIN\n"
        "IF player . GETITEMAMOUNT \"Key\" = 0\nBEGIN\nSAY DLG_NOKEY\nEND\n"
        "ELSE\nBEGIN\nChoice Accept DLG_ACCEPT\nChoice Decline DLG_DECLINE\n"
        "WAIT RESPONSE\n:Accept\nSET quest_stage = 2\nADD quest_stage 3\nJUMP Finish\n"
        ":Decline\nSET quest_stage = 9\n:Finish\nSAY DLG_DONE\nEND\nEND\nEND\nEND\n";
    static const uint8_t tail[] = {0xAA, 0xBB, 0xCC, 0xDD};
    struct rvn_script_bank bank;
    struct rvn_script_vm vm;
    int key_count = 0; int32_t val;
    uint64_t digest = 0;
    struct test_ctx ctx = {0, 0};
    struct rvn_script_query_ctx query = {.user = &ctx, .get_item_amount = mock_item_amount,
                                         .get_actor_stat = mock_actor_stat};
    rvn_script_bank_init(&bank);
    CHECK(rvn_script_bank_add_bytes(&bank, "dialogue.s", (const uint8_t *)script,
                                    sizeof script - 1) == RVN_SCRIPT_OK);
    for (int run = 0; run < 3; ++run) {
        key_count = run != 0;
        ctx.key_count = key_count;
        struct rvn_sav sav;
        struct rvn_sav_var seed = {.name_len = 9, .name = "init_flag", .value = 7};
        uint8_t *bytes = NULL; size_t len = 0;
        key_count = run != 0;
        rvn_sav_init(&sav); rvn_script_vm_init(&vm, &bank);
        if (key_count) {
            sav.version = RVN_SAVE_VERSION;             sav.vars = malloc(sizeof seed); sav.tail = malloc(sizeof tail);
            CHECK(sav.vars && sav.tail);
            sav.vars[0] = seed; sav.var_count = 1;
            memcpy(sav.tail, tail, sizeof tail); sav.tail_len = sizeof tail;
            rvn_script_vm_import_sav(&vm, &sav);
        }
        CHECK(rvn_script_vm_start(&vm, rvn_script_bank_find_trigger(&bank, RVN_SCRIPT_TRIG_DIALOG, "Gatekeeper", 0, NULL)) == RVN_SCRIPT_OK);
        CHECK(rvn_script_vm_step(&vm, &query) == RVN_SCRIPT_OK);
        if (!key_count) {
            CHECK(vm.event_count == 1 && vm.events[0].kind == RVN_SCRIPT_EV_SAY && strcmp(vm.events[0].text, "DLG_NOKEY") == 0);
            CHECK(!rvn_script_vm_get_var(&vm, "quest_stage", &val));
        } else {
            CHECK(vm.state == RVN_SCRIPT_VM_WAIT_RESPONSE && vm.choice_count == 2);
            rvn_script_vm_choose(&vm, 0);             CHECK(rvn_script_vm_step(&vm, &query) == RVN_SCRIPT_OK && rvn_script_vm_get_var(&vm, "quest_stage", &val) && val == 5);
            CHECK(rvn_script_vm_get_var(&vm, "init_flag", &val) && val == 7);
            rvn_script_vm_export_sav(&vm, &sav);
            CHECK(sav.tail_len == sizeof tail && memcmp(sav.tail, tail, sizeof tail) == 0 && rvn_sav_write(&sav, &bytes, &len) == RVN_SAVE_OK);
            if (run == 1) digest = rvn_script_vm_digest(&vm); else CHECK(rvn_script_vm_digest(&vm) == digest);
        }
        CHECK(vm.state == RVN_SCRIPT_VM_DONE); free(bytes); rvn_sav_free(&sav); rvn_script_vm_free(&vm);
    }
    rvn_script_bank_free(&bank);
}
static void test_retail_scripts_optional(void) {
    const char *owner = getenv("RVN_OWNER_DIR");
    if (!owner || !*owner) return;
    struct rvn_vfs vfs;
    struct rvn_script_bank bank = {0};
    struct rvn_sav sav = {0};
    uint8_t *buf = NULL, *out_buf = NULL;
    size_t len = 0, out_len = 0;
    rvn_vfs_init(&vfs);
    CHECK(rvn_vfs_mount_zip_under(&vfs, owner, "Modules/Ahkuilon.rvm") == RVN_VFS_OK);
    CHECK(rvn_vfs_mount_zip_under(&vfs, owner, "resources.rvr") == RVN_VFS_OK);
    CHECK(rvn_script_bank_load_vfs_prefix(&bank, &vfs, "") == RVN_SCRIPT_OK);
    CHECK(bank.doc_count == 11 && bank.trigger_count > 100);
    CHECK(rvn_script_bank_digest(&bank) != 0);

    CHECK(rvn_vfs_read(&vfs, "newgame.sav", RVN_SAVE_MAX_BYTES, &buf, &len) == RVN_VFS_OK);
    CHECK(rvn_sav_parse(buf, len, &sav) == RVN_SAVE_OK);
    CHECK(sav.var_count == 82 && sav.tail_len == 996);
    free(buf);

    const struct rvn_script_trigger *cube =
        rvn_script_bank_find_trigger(&bank, RVN_SCRIPT_TRIG_CUBE, NULL, 0, NULL);
    CHECK(cube != NULL);
    struct rvn_script_vm vm[2];
    for (size_t run = 0; run < 2; ++run) {
        rvn_script_vm_init(&vm[run], &bank);
        rvn_script_vm_import_sav(&vm[run], &sav);
        rvn_script_vm_set_var(&vm[run], "rvn_test_flag", 42);
    }
    rvn_script_vm_export_sav(&vm[0], &sav);
    CHECK(sav.tail_len == 996);
    const struct rvn_sav_var *flag = rvn_sav_find_var(&sav, "rvn_test_flag");
    CHECK(flag && flag->value == 42);
    CHECK(rvn_sav_write(&sav, &out_buf, &out_len) == RVN_SAVE_OK);
    free(out_buf);

    for (size_t run = 0; run < 2; ++run) {
        CHECK(rvn_script_vm_start(&vm[run], cube) == RVN_SCRIPT_OK);
        for (unsigned tick = 0; tick < 64; ++tick)
            CHECK(rvn_script_vm_step(&vm[run], NULL) == RVN_SCRIPT_OK);
        CHECK(vm[run].state != RVN_SCRIPT_VM_FAULT);
    }
    CHECK(rvn_script_vm_digest(&vm[0]) == rvn_script_vm_digest(&vm[1]));
    for (size_t run = 0; run < 2; ++run) rvn_script_vm_free(&vm[run]);
    rvn_sav_free(&sav);
    rvn_script_bank_free(&bank);
    rvn_vfs_destroy(&vfs);
}

static int mock_rel_pos(void *user, const char *actor, int32_t *x, int32_t *y, int32_t *z) {
    (void)user;
    if (actor && strcmp(actor, "HeroBox") == 0) { *x = 100; *y = 100; *z = 0; return 1; }
    *x = 120; *y = 140; *z = 0;
    return 1;
}

static int mock_stat_ext(void *user, const char *actor, const char *stat_name, int32_t *out_val) {
    (void)user; (void)stat_name;
    if (actor && strcmp(actor, "MissingNpc") == 0) return 0;
    if (actor && strcmp(actor, "DeadNpc") == 0) { *out_val = 0; return 1; }
    return 0;
}

static void test_step4_extended_ops(void) {
    static const char src[] =
        "OBJECT \"SardokR\"\n"
        "BEGIN\n"
        "  CUBE 10,10,0 20,20,10\n"
        "  BEGIN\n"
        "    NOWAIT ADD gvortex\n"
        "    GOTO 100 200\n"
        "    GOTO TargetLbl\n"
        "    SET SKIPPED = 1\n"
        "    :TargetLbl\n"
        "    PIVOTOBJECT Player\n"
        "    TOGGLE PAUSE = 1\n"
        "    DELETE\n"
        "    ADDINV \"Soul Cleaver\"\n"
        "    SCROLLTO 300 400\n"
        "    CENTERON Player\n"
        "  END\n"
        "END\n"
        "OBJECT \"Baez\"\n"
        "BEGIN\n"
        "  CUBE 50,50,0 60,60,10\n"
        "  BEGIN\n"
        "    BAEZ.STAT AGGRESSIVE = 1\n"
        "  END\n"
        "END\n";
    struct rvn_script_bank bank;
    struct rvn_script_vm vm;
    rvn_script_bank_init(&bank);
    CHECK(rvn_script_bank_add_bytes(&bank, "doc_a.s", (const uint8_t *)src, sizeof src - 1) == RVN_SCRIPT_OK);
    int doc = rvn_script_bank_find_doc(&bank, "doc_a");
    CHECK(doc == 0);
    size_t idx = 0, idx2 = 0;
    const struct rvn_script_trigger *trig =
        rvn_script_bank_find_cube_doc(&bank, doc, "player", 15, 15, 5, 0, &idx);
    CHECK(trig != NULL);
    const struct rvn_script_trigger *t2 =
        rvn_script_bank_find_trigger_doc(&bank, doc, RVN_SCRIPT_TRIG_CUBE, "Baez", 0, &idx2);
    CHECK(t2 != NULL && idx2 != idx);

    rvn_script_vm_init(&vm, &bank);
    CHECK(rvn_script_vm_start(&vm, trig) == RVN_SCRIPT_OK);
    CHECK(rvn_script_vm_step(&vm, NULL) == RVN_SCRIPT_OK);
    int32_t skipped = 0;
    CHECK(rvn_script_vm_get_var(&vm, "SKIPPED", &skipped) == 0);
    CHECK(vm.event_count >= 8);
    CHECK(vm.events[0].kind == RVN_SCRIPT_EV_ADD && vm.events[0].nowait == 1);
    CHECK(vm.events[1].kind == RVN_SCRIPT_EV_GOTO && vm.events[1].x == 100 && vm.events[1].y == 200);
    int seen_pivot = 0, seen_toggle = 0, seen_del = 0, seen_inv = 0, seen_scroll = 0, seen_center = 0;
    for (uint32_t i = 0; i < vm.event_count; ++i) {
        const struct rvn_script_event *ev = &vm.events[i];
        if (ev->kind == RVN_SCRIPT_EV_PIVOT && strcmp(ev->key, "OBJECT") == 0) seen_pivot = 1;
        if (ev->kind == RVN_SCRIPT_EV_TOGGLE && ev->value == 1) seen_toggle = 1;
        if (ev->kind == RVN_SCRIPT_EV_DELETE) seen_del = 1;
        if (ev->kind == RVN_SCRIPT_EV_INV) seen_inv = 1;
        if (ev->kind == RVN_SCRIPT_EV_SCROLLTO && ev->x == 300 && ev->y == 400 && ev->value == 1) seen_scroll = 1;
        if (ev->kind == RVN_SCRIPT_EV_CENTERON) seen_center = 1;
    }
    CHECK(seen_pivot && seen_toggle && seen_del && seen_inv && seen_scroll && seen_center);

    rvn_script_vm_clear_events(&vm);
    CHECK(rvn_script_vm_start(&vm, t2) == RVN_SCRIPT_OK);
    CHECK(rvn_script_vm_step(&vm, NULL) == RVN_SCRIPT_OK);
    CHECK(vm.event_count == 1 && vm.events[0].kind == RVN_SCRIPT_EV_STAT && vm.events[0].value == 1);

    static const char src2[] =
        "CUBE 0,0,0 10,10,10\nBEGIN\nSET VX = 250\nplayer.GOTO VX 350\n"
        "GOTORELATIVEDISTANCE Target 10 -20\nFACE 64\nFACEOBJECT Player\n"
        "IF player.ISATRELATIVEPOSITION HeroBox 20 40 = 1\nBEGIN\nSET RELOK = 1\nEND\n"
        "IF MissingNpc.STAT HEALTH = 0\nBEGIN\nSET BADSTAT = 1\nEND\n"
        "IF MissingNpc.STAT HEALTH < 1\nBEGIN\nSET BADSTAT = 1\nEND\n"
        "IF DeadNpc.STAT HEALTH = 0\nBEGIN\nSET DEADOK = 1\nEND\n"
        "player.GOTORELATIVEP Target 5 10\n"
        "END\n";
    CHECK(rvn_script_bank_add_bytes(&bank, "rel.s", (const uint8_t *)src2, sizeof src2 - 1) == RVN_SCRIPT_OK);
    const struct rvn_script_trigger *t3 = rvn_script_bank_find_cube_doc(&bank, 1, NULL, 5, 5, 5, 0, NULL);
    CHECK(t3 != NULL);
    rvn_script_vm_clear_events(&vm);
    struct rvn_script_query_ctx qrel = { .get_actor_pos = mock_rel_pos, .get_actor_stat = mock_stat_ext };
    CHECK(rvn_script_vm_start(&vm, t3) == RVN_SCRIPT_OK);
    CHECK(rvn_script_vm_step(&vm, &qrel) == RVN_SCRIPT_OK);
    int32_t relok = 0, badstat = 0, deadok = 0;
    CHECK(rvn_script_vm_get_var(&vm, "RELOK", &relok) == 1 && relok == 1);
    CHECK(rvn_script_vm_get_var(&vm, "BADSTAT", &badstat) == 0);
    CHECK(rvn_script_vm_get_var(&vm, "DEADOK", &deadok) == 1 && deadok == 1);
    CHECK(vm.event_count == 5);
    CHECK(vm.events[0].kind == RVN_SCRIPT_EV_GOTO && vm.events[0].x == 250 && vm.events[0].y == 350);
    CHECK(vm.events[1].kind == RVN_SCRIPT_EV_GOTO && vm.events[1].value == 1);
    CHECK(vm.events[2].kind == RVN_SCRIPT_EV_PIVOT && vm.events[2].value == 64);
    CHECK(vm.events[3].kind == RVN_SCRIPT_EV_PIVOT && strcmp(vm.events[3].key, "OBJECT") == 0);
    CHECK(vm.events[4].kind == RVN_SCRIPT_EV_GOTO && vm.events[4].value == 1);

    rvn_script_vm_free(&vm);
    rvn_script_bank_free(&bank);
}

int main(void) {
    test_cube_fade_and_budget();
    test_dialogue_sav_and_replay();
    test_retail_scripts_optional();
    test_step4_extended_ops();
    return 0;
}
