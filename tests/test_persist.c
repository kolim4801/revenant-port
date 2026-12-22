#define _POSIX_C_SOURCE 200809L
#include "sim/persist.h"
#include "sim/script.h"
#include "fmt/save.h"
#include "vfs/vfs.h"
#include "core/core.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef RVN_TEST_TMP_DIR
#define RVN_TEST_TMP_DIR "/var/tmp/rvn_tmp_persist"
#endif
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); exit(EXIT_FAILURE); } } while (0)

static void join_path(char *dst, size_t cap, const char *dir, const char *name)
{
    int written = snprintf(dst, cap, "%s/%s", dir, name);
    CHECK(written >= 0 && (size_t)written < cap);
}

static uint8_t *read_raw_file(const char *path, size_t *len)
{
    FILE *file = fopen(path, "rb"); CHECK(file != NULL);
    CHECK(fseek(file, 0, SEEK_END) == 0);
    long size = ftell(file); CHECK(size >= 0 && (uintmax_t)size <= SIZE_MAX);
    rewind(file);
    uint8_t *bytes = malloc(size ? (size_t)size : 1); CHECK(bytes != NULL);
    *len = (size_t)size;
    CHECK(fread(bytes, 1, *len, file) == *len && !ferror(file));
    CHECK(fclose(file) == 0);
    return bytes;
}

static void test_sav_chr_atomic_and_bak(const char *dir)
{
    char path[4096], bak[4096]; size_t first_len, bak_len;
    uint8_t tail[] = {1, 2, 3, 4};
    struct rvn_sav_var stage = {.name_len = 5, .name = "stage", .value = 1};
    struct rvn_sav sav = {.version = RVN_SAVE_VERSION, .module_name = "ahkuilon", .var_count = 1, .vars = &stage, .tail = tail, .tail_len = sizeof tail}, loaded_sav;
    join_path(path, sizeof path, dir, "test.sav"); join_path(bak, sizeof bak, dir, "test.sav.bak");
    rvn_sav_init(&loaded_sav); CHECK(rvn_persist_sav_save_file(path, &sav) == RVN_PERSIST_OK); CHECK(rvn_persist_sav_load_file(path, &loaded_sav) == RVN_PERSIST_OK);
    CHECK(loaded_sav.version == RVN_SAVE_VERSION && strcmp(loaded_sav.module_name, sav.module_name) == 0 && loaded_sav.var_count == 1 && loaded_sav.vars[0].name_len == 5 && strcmp(loaded_sav.vars[0].name, stage.name) == 0 && loaded_sav.vars[0].value == 1 && loaded_sav.tail_len == sizeof tail && memcmp(loaded_sav.tail, tail, sizeof tail) == 0);
    rvn_sav_free(&loaded_sav); uint8_t *first_sav = read_raw_file(path, &first_len); stage.value = 2;
    CHECK(rvn_persist_sav_save_file(path, &sav) == RVN_PERSIST_OK); uint8_t *backup = read_raw_file(bak, &bak_len); CHECK(bak_len == first_len && memcmp(backup, first_sav, first_len) == 0); free(backup); free(first_sav);
    rvn_sav_init(&loaded_sav); CHECK(rvn_persist_sav_load_file(path, &loaded_sav) == RVN_PERSIST_OK); CHECK(loaded_sav.var_count == 1 && loaded_sav.vars[0].value == 2); rvn_sav_free(&loaded_sav); CHECK(unlink(bak) == 0); CHECK(unlink(path) == 0);
    struct rvn_chr chr = {.version = RVN_SAVE_VERSION, .body_size = 29, .primary_size = 25, .name_len = 5, .name = "Locke", .x = 100, .y = 200, .z = 10, .tail = tail, .tail_len = sizeof tail}, loaded_chr;
    join_path(path, sizeof path, dir, "test.chr"); join_path(bak, sizeof bak, dir, "test.chr.bak");
    CHECK(rvn_persist_chr_save_file(path, &chr) == RVN_PERSIST_OK); uint8_t *first_chr = read_raw_file(path, &first_len); chr.x = 333;
    CHECK(rvn_persist_chr_save_file(path, &chr) == RVN_PERSIST_OK); backup = read_raw_file(bak, &bak_len); CHECK(bak_len == first_len && memcmp(backup, first_chr, first_len) == 0); free(backup); free(first_chr);
    rvn_chr_init(&loaded_chr); CHECK(rvn_persist_chr_load_file(path, &loaded_chr) == RVN_PERSIST_OK); CHECK(loaded_chr.x == 333); rvn_chr_free(&loaded_chr); CHECK(unlink(bak) == 0); CHECK(unlink(path) == 0);
}

static void test_snapshot_roundtrip_and_negatives(const char *dir)
{
    struct rvn_persist_snapshot snap, loaded, bad;
    struct rvn_script_vm vm;
    char path[512];
    uint8_t *buf = NULL;
    size_t len = 0;
    rvn_persist_snapshot_init(&snap);
    rvn_persist_snapshot_init(&loaded);
    rvn_persist_snapshot_init(&bad);
    snap.rng_seed = 12345;
    snap.sim_tick = 678;
    strcpy(snap.module_name, "ahkuilon");
    strcpy(snap.hero_name, "Locke");
    snap.level_id = 2;
    snap.pos_x = 6896; snap.pos_y = 10192; snap.pos_z = 37; snap.facing = 4;
    snap.hp = 80; snap.mana = 30; snap.stamina = 45;
    snap.xp = 1200; snap.char_level = 3; snap.gold = 75;
    for (unsigned i = 0; i < 6; ++i) snap.stats[i] = 10 + i;
    for (unsigned i = 0; i < 11; ++i) snap.skills[i] = 20 + i;
    snap.item_count = 2;
    snap.items[0] = (struct rvn_persist_item){
        .class_id = 1, .type_id = 11, .quantity = 2, .equipped = 0, .slot = 0,
    };
    snap.items[1] = (struct rvn_persist_item){
        .class_id = 2, .type_id = 42, .quantity = 1, .equipped = 1, .slot = 1,
    };
    CHECK(rvn_persist_snapshot_set_var(&snap, "miststate", 4) == RVN_PERSIST_OK);
    CHECK(rvn_persist_snapshot_set_var(&snap, "rahulstate", 1) == RVN_PERSIST_OK);
    rvn_script_vm_init(&vm, NULL);
    rvn_persist_snapshot_sync_to_vm(&snap, &vm);
    rvn_script_vm_set_var(&vm, "miststate", 6);
    rvn_script_vm_set_var(&vm, "new_var", 9);
    rvn_persist_snapshot_sync_from_vm(&snap, &vm);
    join_path(path, sizeof path, dir, "slot0.rvns");
    CHECK(rvn_persist_snapshot_save_file(path, &snap) == RVN_PERSIST_OK);
    CHECK(rvn_persist_snapshot_load_file(path, &loaded) == RVN_PERSIST_OK);
    CHECK(rvn_persist_snapshot_digest(&snap) == rvn_persist_snapshot_digest(&loaded));
    CHECK(loaded.level_id == 2 && loaded.pos_x == 6896 &&
          loaded.pos_y == 10192 && loaded.pos_z == 37 && loaded.facing == 4);
    CHECK(loaded.item_count == 2);
    CHECK(loaded.items[0].class_id == 1 && loaded.items[0].type_id == 11 &&
          loaded.items[0].quantity == 2 && loaded.items[0].equipped == 0 &&
          loaded.items[0].slot == 0);
    CHECK(loaded.items[1].class_id == 2 && loaded.items[1].type_id == 42 &&
          loaded.items[1].quantity == 1 && loaded.items[1].equipped == 1 &&
          loaded.items[1].slot == 1);
    CHECK(loaded.var_count == 3 &&
          strcmp(loaded.vars[0].name, "miststate") == 0 && loaded.vars[0].value == 6 &&
          strcmp(loaded.vars[1].name, "rahulstate") == 0 && loaded.vars[1].value == 1 &&
          strcmp(loaded.vars[2].name, "new_var") == 0 && loaded.vars[2].value == 9);
    CHECK(unlink(path) == 0);
    CHECK(rvn_persist_snapshot_encode(&snap, &buf, &len) == RVN_PERSIST_OK);
    CHECK(rvn_persist_snapshot_decode(buf, 100, &bad) == RVN_PERSIST_ERR_FORMAT);
    CHECK(rvn_persist_snapshot_decode(buf, len - 1, &bad) == RVN_PERSIST_ERR_CHECKSUM);
    buf[40] ^= 1u; CHECK(rvn_persist_snapshot_decode(buf, len, &bad) == RVN_PERSIST_ERR_CHECKSUM); buf[40] ^= 1u;
    buf[0] ^= 1u; CHECK(rvn_persist_snapshot_decode(buf, len, &bad) == RVN_PERSIST_ERR_FORMAT); buf[0] ^= 1u;
    uint8_t version = buf[4]; buf[4] = 99;
    CHECK(rvn_persist_snapshot_decode(buf, len, &bad) == RVN_PERSIST_ERR_FORMAT); buf[4] = version;
    uint8_t *extra = malloc(len + 1); CHECK(extra != NULL);
    memcpy(extra, buf, len - 8); extra[len - 8] = 0;
    struct rvn_hash hash; rvn_hash_init(&hash); rvn_hash_bytes(&hash, extra, len - 7);
    uint64_t checksum = rvn_hash_digest(&hash);
    for (unsigned i = 0; i < 8; ++i) extra[len - 7 + i] = (uint8_t)(checksum >> (8 * i));
    CHECK(rvn_persist_snapshot_decode(extra, len + 1, &bad) == RVN_PERSIST_ERR_FORMAT);

    rvn_hash_init(&hash);
    rvn_hash_bytes(&hash, extra, len - 9);
    checksum = rvn_hash_digest(&hash);
    for (unsigned i = 0; i < 8; ++i) extra[len - 9 + i] = (uint8_t)(checksum >> (8 * i));
    CHECK(rvn_persist_snapshot_decode(extra, len - 1, &bad) == RVN_PERSIST_ERR_FORMAT);
    free(extra); free(buf); rvn_script_vm_free(&vm);
    rvn_persist_snapshot_free(&bad); rvn_persist_snapshot_free(&loaded); rvn_persist_snapshot_free(&snap);
}
static void test_retail_persist_optional(const char *dir)
{
    const char *root = getenv("RVN_OWNER_DIR"); if (root == NULL || *root == '\0') return;
    struct rvn_vfs vfs; struct rvn_sav sav, loaded_sav;
    char path[4096], bak[4096];
    uint8_t *raw_sav, *raw_chr; size_t raw_len, saved_len;
    rvn_vfs_init(&vfs);
    CHECK(rvn_vfs_mount_zip_under(&vfs, root, "Modules/Ahkuilon.rvm") == RVN_VFS_OK);
    CHECK(rvn_vfs_read(&vfs, "newgame.sav", RVN_SAVE_MAX_BYTES, &raw_sav, &raw_len) == RVN_VFS_OK);
    rvn_sav_init(&sav); rvn_sav_init(&loaded_sav);
    CHECK(rvn_sav_parse(raw_sav, raw_len, &sav) == RVN_SAVE_OK);
    CHECK(sav.var_count == 82 && sav.tail_len == 996);
    join_path(path, sizeof path, dir, "retail.sav"); join_path(bak, sizeof bak, dir, "retail.sav.bak");
    CHECK(rvn_persist_sav_save_file(path, &sav) == RVN_PERSIST_OK);
    uint8_t *saved1 = read_raw_file(path, &saved_len); CHECK(saved_len == raw_len && memcmp(saved1, raw_sav, raw_len) == 0); free(saved1);
    sav.vars[0].value += 1; CHECK(rvn_persist_sav_save_file(path, &sav) == RVN_PERSIST_OK);
    uint8_t *backup = read_raw_file(bak, &saved_len); CHECK(saved_len == raw_len && memcmp(backup, raw_sav, raw_len) == 0); free(backup);
    CHECK(rvn_persist_sav_load_file(path, &loaded_sav) == RVN_PERSIST_OK);
    CHECK(loaded_sav.tail_len == 996 && loaded_sav.var_count == 82 && loaded_sav.vars[0].value == sav.vars[0].value);
    rvn_sav_free(&loaded_sav); rvn_sav_free(&sav); free(raw_sav); rvn_vfs_destroy(&vfs);
    CHECK(unlink(path) == 0); CHECK(unlink(bak) == 0);
    struct rvn_vfs_entry_info *entries;
    struct rvn_chr chr, loaded_chr;
    size_t count, i; rvn_vfs_init(&vfs);
    CHECK(rvn_vfs_mount_zip_under(&vfs, root, "Modules/Deathmatch1.rvm") == RVN_VFS_OK);
    CHECK(rvn_vfs_list(&vfs, "", &entries, &count) == RVN_VFS_OK);
    for (i = 0; i < count; ++i) {
        size_t len = strlen(entries[i].path);
        if (len >= 4 && strcmp(entries[i].path + len - 4, ".chr") == 0)
            break;
    }
    CHECK(i < count); CHECK(rvn_vfs_read(&vfs, entries[i].path, RVN_SAVE_MAX_BYTES, &raw_chr, &raw_len) == RVN_VFS_OK);
    free(entries); rvn_vfs_destroy(&vfs);
    rvn_chr_init(&chr); rvn_chr_init(&loaded_chr);
    CHECK(rvn_chr_parse(raw_chr, raw_len, &chr) == RVN_SAVE_OK);
    join_path(path, sizeof path, dir, "retail.chr"); join_path(bak, sizeof bak, dir, "retail.chr.bak");
    CHECK(rvn_persist_chr_save_file(path, &chr) == RVN_PERSIST_OK);
    saved1 = read_raw_file(path, &saved_len); CHECK(saved_len == raw_len && memcmp(saved1, raw_chr, raw_len) == 0); free(saved1); free(raw_chr);
    chr.x += 17; chr.y += 23; CHECK(rvn_persist_chr_save_file(path, &chr) == RVN_PERSIST_OK);
    CHECK(rvn_persist_chr_load_file(path, &loaded_chr) == RVN_PERSIST_OK);
    CHECK(loaded_chr.x == chr.x && loaded_chr.y == chr.y && loaded_chr.tail_len == chr.tail_len);
    rvn_chr_free(&loaded_chr); rvn_chr_free(&chr); CHECK(unlink(path) == 0); CHECK(unlink(bak) == 0);
}

int main(void)
{
    CHECK(mkdir(RVN_TEST_TMP_DIR, 0700) == 0 || errno == EEXIST);
    char tmp_root[] = RVN_TEST_TMP_DIR "/run.XXXXXX";
    char *dir = mkdtemp(tmp_root); CHECK(dir != NULL);
    test_sav_chr_atomic_and_bak(dir);
    test_snapshot_roundtrip_and_negatives(dir);
    test_retail_persist_optional(dir);
    CHECK(rmdir(dir) == 0);
    return 0;
}
