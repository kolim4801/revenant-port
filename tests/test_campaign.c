#define _POSIX_C_SOURCE 200809L
#include "sim/campaign.h"
#include "vfs/vfs.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(EXIT_FAILURE); } } while (0)

static void make_tmp_dir(char dir[256])
{
    if (mkdir(RVN_TEST_TMP_DIR, 0700) != 0 && errno != EEXIST)
        CHECK(0);
    CHECK(snprintf(dir, 256, "%s/runXXXXXX", RVN_TEST_TMP_DIR) < 256);
    CHECK(mkdtemp(dir) != NULL);
}

static void cleanup_tmp(const char *dir, const char *p1, const char *p2, const char *p3)
{
    if (p1 != NULL) (void)unlink(p1);
    if (p2 != NULL) (void)unlink(p2);
    if (p3 != NULL) (void)unlink(p3);
    CHECK(rmdir(dir) == 0);
    (void)rmdir(RVN_TEST_TMP_DIR);
}

static void write_text_file(const char *path, const char *text)
{
    FILE *file = fopen(path, "wb");
    const size_t len = strlen(text);
    CHECK(file != NULL);
    CHECK(fwrite(text, 1, len, file) == len);
    CHECK(fclose(file) == 0);
}

static void init_synth_campaign(struct rvn_vfs *vfs, struct rvn_campaign *c)
{
    rvn_campaign_init(c, "SynthMod", 0xCAFEu);
    CHECK(rvn_campaign_load_vfs(c, vfs, NULL, NULL, NULL) == RVN_CAMPAIGN_OK);
    c->inv.gold = 75;
}

static void synthetic_gate(void)
{
    char dir[256], qpath[320], spath[320], bpath[320];
    make_tmp_dir(dir);
    snprintf(qpath, sizeof qpath, "%s/quest.s", dir);
    snprintf(spath, sizeof spath, "%s/mid.rvns", dir);
    snprintf(bpath, sizeof bpath, "%s/mid.rvns.bak", dir);
    write_text_file(qpath,
        "CUBE 10, 0, 0, 20, 10, 10\nBEGIN\nSET QUEST_STAGE = 1\nPlayer . POS 40, 0, 0\nCONTROL ON\nEND\n"
        "DIALOG Guide\nBEGIN\nIF Player . STAT GOLD >= 50\nBEGIN\nChoice ACCEPT \"Accept\"\nChoice DECLINE \"Later\"\nWAIT RESPONSE\n"
        ":ACCEPT\nSET QUEST_STAGE = 2\nPlayer . STAT XP = 100\nEXIT\n:DECLINE\nSET QUEST_STAGE = 9\nEXIT\nEND\nEND\n");

    struct rvn_vfs vfs;
    rvn_vfs_init(&vfs);
    CHECK(rvn_vfs_mount_dir(&vfs, dir) == RVN_VFS_OK);
    struct rvn_campaign a, b, b2;
    struct rvn_campaign_audit audit;
    int32_t v = 0;
    init_synth_campaign(&vfs, &a);
    CHECK(rvn_campaign_audit_content(&a, &audit) == RVN_CAMPAIGN_OK &&
          audit.script_doc_count == 1 && audit.cube_triggers == 1 &&
          audit.dialog_triggers == 1 && audit.missing_count == 0);
    for (int i = 0; i < 12; ++i) CHECK(rvn_campaign_step(&a, 1, 0, 0) == RVN_CAMPAIGN_OK);
    CHECK(rvn_script_vm_get_var(&a.vm, "QUEST_STAGE", &v) && v == 1 &&
          a.hero.x > 40 && a.teleports == 1 && a.vm.state == RVN_SCRIPT_VM_DONE);
    CHECK(rvn_campaign_record_checkpoint(&a, "cube_cleared") == RVN_CAMPAIGN_OK);
    CHECK(rvn_campaign_trigger(&a, RVN_SCRIPT_TRIG_DIALOG, "Guide") == RVN_CAMPAIGN_OK);
    CHECK(rvn_campaign_step(&a, 0, 0, 0) == RVN_CAMPAIGN_OK);
    CHECK(a.vm.state == RVN_SCRIPT_VM_WAIT_RESPONSE && a.vm.choice_count == 2);
    CHECK(rvn_campaign_choose(&a, 0) == RVN_CAMPAIGN_OK);
    for (int i = 0; i < 4; ++i) CHECK(rvn_campaign_step(&a, 0, 0, 0) == RVN_CAMPAIGN_OK);
    CHECK(rvn_script_vm_get_var(&a.vm, "QUEST_STAGE", &v) && v == 2 &&
          a.sheet.xp == 100 && a.dialogue_choices == 1);
    CHECK(rvn_campaign_record_checkpoint(&a, "quest_done") == RVN_CAMPAIGN_OK);
    uint64_t digest_a = rvn_campaign_digest(&a);

    struct rvn_persist_snapshot snap = {0}, snap2 = {0};
    init_synth_campaign(&vfs, &b);
    for (int i = 0; i < 12; ++i) CHECK(rvn_campaign_step(&b, 1, 0, 0) == RVN_CAMPAIGN_OK);
    CHECK(rvn_campaign_to_snapshot(&b, &snap) == RVN_CAMPAIGN_OK);
    CHECK(rvn_persist_snapshot_save_file(spath, &snap) == RVN_PERSIST_OK);
    rvn_campaign_free(&b);
    rvn_persist_snapshot_free(&snap);
    init_synth_campaign(&vfs, &b2);
    CHECK(rvn_persist_snapshot_load_file(spath, &snap2) == RVN_PERSIST_OK);
    CHECK(rvn_campaign_from_snapshot(&b2, &snap2) == RVN_CAMPAIGN_OK);
    CHECK(rvn_campaign_digest(&b2) == a.checkpoints[0].digest);
    CHECK(rvn_campaign_trigger(&b2, RVN_SCRIPT_TRIG_DIALOG, "Guide") == RVN_CAMPAIGN_OK);
    CHECK(rvn_campaign_step(&b2, 0, 0, 0) == RVN_CAMPAIGN_OK);
    CHECK(rvn_campaign_choose(&b2, 0) == RVN_CAMPAIGN_OK);
    for (int i = 0; i < 4; ++i) CHECK(rvn_campaign_step(&b2, 0, 0, 0) == RVN_CAMPAIGN_OK);
    CHECK(rvn_campaign_digest(&b2) == digest_a);

    uint8_t facing = snap2.facing;
    snap2.facing = 9;
    CHECK(rvn_campaign_from_snapshot(&b2, &snap2) != RVN_CAMPAIGN_OK);
    snap2.facing = facing;
    snap2.gold = -1;
    CHECK(rvn_campaign_from_snapshot(&b2, &snap2) != RVN_CAMPAIGN_OK);
    rvn_campaign_free(&a);
    rvn_campaign_free(&b2);
    rvn_persist_snapshot_free(&snap2);
    rvn_vfs_destroy(&vfs);
    cleanup_tmp(dir, qpath, spath, bpath);
}

static void owner_gate(const char *root)
{
    struct rvn_vfs mod_vfs, res_vfs, img_vfs;
    struct rvn_campaign a, b, b2;
    struct rvn_campaign_audit audit;
    struct rvn_persist_snapshot snap = {0}, snap2 = {0};
    char dir[256], spath[320], bpath[320];

    rvn_vfs_init(&mod_vfs);
    rvn_vfs_init(&res_vfs);
    rvn_vfs_init(&img_vfs);
    CHECK(rvn_vfs_mount_zip_under(&mod_vfs, root, "Modules/Ahkuilon.rvm") == RVN_VFS_OK);
    CHECK(rvn_vfs_mount_zip_under(&res_vfs, root, "resources.rvr") == RVN_VFS_OK);
    CHECK(rvn_vfs_mount_zip_under(&img_vfs, root, "imagery.rvi") == RVN_VFS_OK);
    rvn_campaign_init(&a, "Ahkuilon", 0xBEEFu);
    CHECK(rvn_campaign_load_vfs(&a, &mod_vfs, &res_vfs, &img_vfs, "newgame.sav") == RVN_CAMPAIGN_OK);
    CHECK(rvn_campaign_audit_content(&a, &audit) == RVN_CAMPAIGN_OK);
    CHECK(audit.script_doc_count == 11 && audit.sav_var_count == 79);
    CHECK(audit.cube_triggers > 0 && audit.dialog_triggers > 0 && audit.use_triggers > 0 &&
          audit.activate_triggers > 0 && audit.always_triggers > 0);
    CHECK(audit.item_type_count >= 100 && audit.location_count > 0 &&
          audit.area_count >= 30 && audit.exit_count >= 100);
    CHECK(audit.area_scripts_matched >= 30 && audit.area_scripts_missing == 0 && audit.missing_count == 0);

    const struct rvn_script_trigger *t = NULL;
    for (size_t i = 0; i < a.scripts.trigger_count; ++i) {
        const struct rvn_script_trigger *candidate = &a.scripts.triggers[i];
        if (candidate->kind == RVN_SCRIPT_TRIG_CUBE && candidate->has_bounds &&
            candidate->min_x > INT32_MIN + 4) {
            t = candidate;
            break;
        }
    }
    CHECK(t != NULL);
    int32_t sx = t->min_x - 4;
    int32_t sy = (int32_t)(((int64_t)t->min_y + t->max_y) / 2);
    int32_t sz = (int32_t)(((int64_t)t->min_z + t->max_z) / 2);
    rvn_campaign_init(&b, "Ahkuilon", 0xBEEFu);
    CHECK(rvn_campaign_load_vfs(&b, &mod_vfs, &res_vfs, &img_vfs, "newgame.sav") == RVN_CAMPAIGN_OK);
    a.hero.x = b.hero.x = sx;
    a.hero.y = b.hero.y = sy;
    a.hero.z = b.hero.z = sz;
    a.active_cube_valid = b.active_cube_valid = 0;
    for (int i = 0; i < 32; ++i) {
        CHECK(rvn_campaign_step(&a, 1, 0, 0) == RVN_CAMPAIGN_OK);
        CHECK(rvn_campaign_step(&b, 1, 0, 0) == RVN_CAMPAIGN_OK);
    }
    for (int i = 0; i < 48 && a.vm.state != RVN_SCRIPT_VM_IDLE && a.vm.state != RVN_SCRIPT_VM_DONE; ++i) {
        if (a.vm.state == RVN_SCRIPT_VM_WAIT_RESPONSE) {
            CHECK(rvn_campaign_choose(&a, 0) == RVN_CAMPAIGN_OK);
            CHECK(rvn_campaign_choose(&b, 0) == RVN_CAMPAIGN_OK);
        }
        CHECK(rvn_campaign_step(&a, 0, 0, 0) == RVN_CAMPAIGN_OK);
        CHECK(rvn_campaign_step(&b, 0, 0, 0) == RVN_CAMPAIGN_OK);
    }
    CHECK(a.vm.state == RVN_SCRIPT_VM_IDLE || a.vm.state == RVN_SCRIPT_VM_DONE);

    make_tmp_dir(dir);
    snprintf(spath, sizeof spath, "%s/ahkuilon.rvns", dir);
    snprintf(bpath, sizeof bpath, "%s/ahkuilon.rvns.bak", dir);
    CHECK(rvn_campaign_to_snapshot(&b, &snap) == RVN_CAMPAIGN_OK);
    CHECK(rvn_persist_snapshot_save_file(spath, &snap) == RVN_PERSIST_OK);
    rvn_campaign_free(&b);
    rvn_persist_snapshot_free(&snap);
    rvn_campaign_init(&b2, "Ahkuilon", 0xBEEFu);
    CHECK(rvn_campaign_load_vfs(&b2, &mod_vfs, &res_vfs, &img_vfs, "newgame.sav") == RVN_CAMPAIGN_OK);
    CHECK(rvn_persist_snapshot_load_file(spath, &snap2) == RVN_PERSIST_OK);
    CHECK(rvn_campaign_from_snapshot(&b2, &snap2) == RVN_CAMPAIGN_OK);
    CHECK(rvn_campaign_digest(&b2) == rvn_campaign_digest(&a));
    for (int i = 0; i < 16; ++i) {
        CHECK(rvn_campaign_step(&a, 1, 0, 0) == RVN_CAMPAIGN_OK);
        CHECK(rvn_campaign_step(&b2, 1, 0, 0) == RVN_CAMPAIGN_OK);
    }
    CHECK(rvn_campaign_digest(&a) == rvn_campaign_digest(&b2));
    rvn_campaign_free(&a);
    rvn_campaign_free(&b2);
    rvn_persist_snapshot_free(&snap2);
    rvn_vfs_destroy(&img_vfs);
    rvn_vfs_destroy(&res_vfs);
    rvn_vfs_destroy(&mod_vfs);
    cleanup_tmp(dir, spath, bpath, NULL);
}

static int mock_arena_stat(void *user, const char *actor, const char *stat_name, int32_t *out_val)
{
    const int32_t *baez_hp = user;
    if (actor && strcmp(actor, "BAEZ") == 0 && stat_name && strcmp(stat_name, "HEALTH") == 0) {
        *out_val = *baez_hp;
        return 1;
    }
    return 0;
}

static void test_dialog_and_always_arena(void)
{
    char dir[256], fpath[320], epath[320];
    make_tmp_dir(dir);
    snprintf(epath, sizeof epath, "%s/english.def", dir);
    snprintf(fpath, sizeof fpath, "%s/forest.s", dir);
    write_text_file(epath, "III9CHI00 \"Well fought, warrior!\"\nI1SAR00 \"Welcome back.\"\n");
    write_text_file(fpath,
        "OBJECT \"CHIEF2\"\nBEGIN\nALWAYS\nBEGIN\n"
        "IF MISTSTATE < 5\nBEGIN\nIF BAEZ.STAT HEALTH < 1\nBEGIN\n"
        "player.ADDINV \"SOUL CLEAVER\"\nSET MISTSTATE = 5\nMARK.DELETE\n"
        "END\nEND\nEND\nEND\n");

    struct rvn_vfs vfs;
    struct rvn_campaign c;
    rvn_vfs_init(&vfs);
    CHECK(rvn_vfs_mount_dir(&vfs, dir) == RVN_VFS_OK);
    rvn_campaign_init(&c, "ArenaMod", 0x1234u);
    CHECK(rvn_campaign_load_vfs(&c, &vfs, NULL, NULL, NULL) == RVN_CAMPAIGN_OK);
    const char *dtxt = rvn_campaign_dialog_text(&c, "III9CHI00");
    CHECK(dtxt && strcmp(dtxt, "Well fought, warrior!") == 0);
    CHECK(rvn_campaign_dialog_text(&c, "MISSING_KEY") == NULL);

    CHECK(rvn_campaign_is_trigger_paused(&c, 0u) == 0);
    rvn_campaign_set_trigger_paused(&c, 0u, 1);
    CHECK(rvn_campaign_is_trigger_paused(&c, 0u) == 1);
    rvn_campaign_set_trigger_paused(&c, 0u, 0);

    int doc = rvn_script_bank_find_doc(&c.scripts, "forest");
    CHECK(doc >= 0);
    rvn_campaign_sync_always_doc(&c, doc);
    CHECK(c.always_count == 1u);

    int32_t baez_hp = 200;
    struct rvn_script_query_ctx qctx = { .user = &baez_hp, .get_actor_stat = mock_arena_stat };
    CHECK(rvn_campaign_step_always(&c, &qctx) == RVN_CAMPAIGN_OK);
    int32_t mist = 0;
    CHECK(rvn_script_vm_get_var(&c.vm, "MISTSTATE", &mist) == 0);

    baez_hp = 0;
    CHECK(rvn_campaign_step_always(&c, &qctx) == RVN_CAMPAIGN_OK);
    CHECK(rvn_script_vm_get_var(&c.vm, "MISTSTATE", &mist) == 1 && mist == 5);
    int seen_inv = 0, seen_del = 0;
    for (uint32_t i = 0; i < c.always_vms[0].event_count; ++i) {
        if (c.always_vms[0].events[i].kind == RVN_SCRIPT_EV_INV) seen_inv = 1;
        if (c.always_vms[0].events[i].kind == RVN_SCRIPT_EV_DELETE &&
            strcmp(c.always_vms[0].events[i].actor, "MARK") == 0) seen_del = 1;
    }
    CHECK(seen_inv && seen_del);

    rvn_campaign_free(&c);
    rvn_vfs_destroy(&vfs);
    cleanup_tmp(dir, epath, fpath, NULL);
}

int main(int argc, char **argv)
{
    synthetic_gate();
    test_dialog_and_always_arena();
    const char *owner = getenv("RVN_OWNER_DIR");
    if ((owner == NULL || *owner == '\0') && argc > 1)
        owner = argv[1];
    if (owner != NULL && *owner != '\0')
        owner_gate(owner);
    return 0;
}
