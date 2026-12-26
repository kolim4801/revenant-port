#define _POSIX_C_SOURCE 200809L
/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sim/persist.h"
#include "sim/script.h"
#include "fmt/save.h"
#include "core/core.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
static unsigned char fold_ascii(unsigned char c)
{ return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c; }
static int eq_ci(const char *a, const char *b) {
    while (*a && fold_ascii((unsigned char)*a) == fold_ascii((unsigned char)*b)) { ++a; ++b; }
    return fold_ascii((unsigned char)*a) == fold_ascii((unsigned char)*b);
}
static enum rvn_persist_err map_save_err(enum rvn_save_err e) {
    switch (e) {
    case RVN_SAVE_OK: return RVN_PERSIST_OK;
    case RVN_SAVE_ERR_ARG: return RVN_PERSIST_ERR_ARG;
    case RVN_SAVE_ERR_LIMIT: return RVN_PERSIST_ERR_LIMIT;
    case RVN_SAVE_ERR_OOM: return RVN_PERSIST_ERR_OOM;
    default: return RVN_PERSIST_ERR_FORMAT;
    }
}
const char *rvn_persist_strerror(enum rvn_persist_err err) {
    static const char *const messages[] = {"success", "invalid argument", "I/O error", "invalid format", "checksum mismatch", "size limit exceeded", "out of memory"};
    return (unsigned)err < sizeof messages / sizeof messages[0] ? messages[err] : "unknown persistence error";
}
static enum rvn_persist_err read_bounded_file(const char *path, size_t max_bytes, uint8_t **out_buf, size_t *out_len) {
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;
    if (!path || !*path || !out_buf || !out_len || !max_bytes) return RVN_PERSIST_ERR_ARG;
    FILE *file = fopen(path, "rb");
    if (!file) return RVN_PERSIST_ERR_IO;
    uint8_t chunk[8192], *buf = NULL;
    size_t total = 0, count;
    enum rvn_persist_err err = RVN_PERSIST_OK;
    while ((count = fread(chunk, 1, sizeof chunk, file)) != 0) {
        if (count > max_bytes - total) { err = RVN_PERSIST_ERR_LIMIT; break; }
        uint8_t *next = realloc(buf, total + count);
        if (!next) { err = RVN_PERSIST_ERR_OOM; break; }
        buf = next; memcpy(buf + total, chunk, count); total += count;
    }
    if (ferror(file)) err = RVN_PERSIST_ERR_IO;
    if (fclose(file) != 0) err = RVN_PERSIST_ERR_IO;
    if (!total && err == RVN_PERSIST_OK) err = RVN_PERSIST_ERR_FORMAT;
    if (err != RVN_PERSIST_OK) free(buf);
    else { *out_buf = buf; *out_len = total; }
    return err;
}

static int sync_parent_dir(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *dir = ".";
    char parent[PATH_MAX];
    if (slash == path) {
        dir = "/";
    } else if (slash) {
        size_t len = (size_t)(slash - path);
        if (len >= sizeof parent) return -1;
        memcpy(parent, path, len);
        parent[len] = '\0';
        dir = parent;
    }
    int fd = open(dir, O_RDONLY);
    if (fd < 0) return -1;
    int synced = fsync(fd) == 0 || errno == EINVAL;
    int close_result = close(fd);
    return synced && close_result == 0 ? 0 : -1;
}
static enum rvn_persist_err write_atomic_file(FILE *in_opt, const uint8_t *buf, size_t len,
                                              const char *dst_path) {
    char tmp_path[PATH_MAX];
    int written = snprintf(tmp_path, sizeof tmp_path, "%s.XXXXXX", dst_path);
    if (written < 0 || (size_t)written >= sizeof tmp_path) return RVN_PERSIST_ERR_LIMIT;
    int fd = mkstemp(tmp_path);
    if (fd < 0) return RVN_PERSIST_ERR_IO;
    FILE *out = fdopen(fd, "wb");
    if (!out) {
        close(fd);
        remove(tmp_path);
        return RVN_PERSIST_ERR_IO;
    }
    enum rvn_persist_err err = RVN_PERSIST_ERR_IO;
    if (in_opt) {
        uint8_t chunk[8192];
        size_t remaining = RVN_PERSIST_MAX_BYTES, count;
        while ((count = fread(chunk, 1, sizeof chunk, in_opt)) != 0) {
            if (count > remaining) { err = RVN_PERSIST_ERR_LIMIT; goto cleanup; }
            if (fwrite(chunk, 1, count, out) != count) goto cleanup;
            remaining -= count;
        }
        if (ferror(in_opt)) goto cleanup;
    } else if (fwrite(buf, 1, len, out) != len) goto cleanup;
    if (fflush(out) != 0 || fsync(fileno(out)) != 0) goto cleanup;
    int close_result = fclose(out);
    out = NULL;
    if (close_result != 0 || rename(tmp_path, dst_path) != 0) goto cleanup;
    if (sync_parent_dir(dst_path) != 0) return RVN_PERSIST_ERR_IO;
    return RVN_PERSIST_OK;
cleanup:
    if (out) fclose(out);
    remove(tmp_path);
    return err;
}
static enum rvn_persist_err write_atomic_verified(const char *path, const uint8_t *buf, size_t len) {
    if (!path || !*path || !buf || !len) return RVN_PERSIST_ERR_ARG;
    if (len > RVN_PERSIST_MAX_BYTES || strlen(path) > PATH_MAX - sizeof(".bak.XXXXXX")) return RVN_PERSIST_ERR_LIMIT;
    char bak[PATH_MAX];
    snprintf(bak, sizeof bak, "%s.bak", path);
    FILE *in = fopen(path, "rb");
    enum rvn_persist_err err;
    if (in) {
        err = write_atomic_file(in, NULL, 0, bak);
        if (fclose(in) != 0 && err == RVN_PERSIST_OK) err = RVN_PERSIST_ERR_IO;
        if (err != RVN_PERSIST_OK) return err;
    } else if (errno != ENOENT) return RVN_PERSIST_ERR_IO;
    err = write_atomic_file(NULL, buf, len, path);
    if (err != RVN_PERSIST_OK) return err;
    uint8_t *rb; size_t rlen;
    err = read_bounded_file(path, len, &rb, &rlen);
    if (err == RVN_PERSIST_OK && (rlen != len || memcmp(rb, buf, len) != 0)) err = RVN_PERSIST_ERR_IO;
    free(rb); return err;
}
void rvn_persist_snapshot_init(struct rvn_persist_snapshot *snap) {
    if (snap) { memset(snap, 0, sizeof *snap); snap->version = RVN_PERSIST_VERSION; }
}
void rvn_persist_snapshot_free(struct rvn_persist_snapshot *snap) {
    if (snap) { free(snap->vars); memset(snap, 0, sizeof *snap); }
}
enum rvn_persist_err rvn_persist_snapshot_set_var(struct rvn_persist_snapshot *snap, const char *name, int32_t value) {
    if (!snap || !name || !*name || (snap->var_count && !snap->vars)) return RVN_PERSIST_ERR_ARG;
    size_t n = strlen(name); if (n >= RVN_PERSIST_NAME_CAP) return RVN_PERSIST_ERR_ARG;
    for (size_t i = 0; i < snap->var_count; ++i) {
        if (!memchr(snap->vars[i].name, '\0', RVN_PERSIST_NAME_CAP)) return RVN_PERSIST_ERR_ARG;
        if (eq_ci(snap->vars[i].name, name)) { snap->vars[i].value = value; return RVN_PERSIST_OK; }
    }
    _Static_assert(RVN_PERSIST_MAX_VARS <= SIZE_MAX / sizeof *snap->vars, "snapshot variables must fit in size_t");
    if (snap->var_count >= RVN_PERSIST_MAX_VARS)
        return RVN_PERSIST_ERR_LIMIT;
    void *vars = realloc(snap->vars, (snap->var_count + 1) * sizeof *snap->vars);
    if (!vars) return RVN_PERSIST_ERR_OOM;
    snap->vars = vars;
    size_t i = snap->var_count++;
    memset(&snap->vars[i], 0, sizeof snap->vars[i]);
    memcpy(snap->vars[i].name, name, n + 1);
    snap->vars[i].value = value;
    return RVN_PERSIST_OK;
}
enum rvn_persist_err rvn_persist_snapshot_sync_from_vm(struct rvn_persist_snapshot *snap, const struct rvn_script_vm *vm) {
    if (!snap || !vm || (vm->var_count && !vm->vars)) return RVN_PERSIST_ERR_ARG;
    if (vm->var_count > RVN_PERSIST_MAX_VARS) return RVN_PERSIST_ERR_LIMIT;
    struct rvn_persist_snapshot copy = {0};
    if (vm->var_count && !(copy.vars = calloc(vm->var_count, sizeof *copy.vars))) return RVN_PERSIST_ERR_OOM;
    for (size_t i = 0; i < vm->var_count; ++i) {
        const char *name = vm->vars[i].name;
        if (!*name || !memchr(name, '\0', RVN_PERSIST_NAME_CAP)) { free(copy.vars); return RVN_PERSIST_ERR_ARG; }
        size_t j = 0;
        while (j < copy.var_count && !eq_ci(copy.vars[j].name, name)) ++j;
        if (j == copy.var_count) { memcpy(copy.vars[j].name, name, strlen(name) + 1); ++copy.var_count; }
        copy.vars[j].value = vm->vars[i].value;
    }
    free(snap->vars); snap->vars = copy.vars; snap->var_count = copy.var_count;
    return RVN_PERSIST_OK;
}
enum rvn_persist_err rvn_persist_snapshot_sync_to_vm(const struct rvn_persist_snapshot *snap, struct rvn_script_vm *vm) {
    if (!snap || !vm || (snap->var_count && !snap->vars)) return RVN_PERSIST_ERR_ARG;
    if (snap->var_count > RVN_PERSIST_MAX_VARS) return RVN_PERSIST_ERR_LIMIT;
    struct rvn_script_vm tmp;
    rvn_script_vm_init(&tmp, vm->bank);
    for (size_t i = 0; i < snap->var_count; ++i) {
        const char *name = snap->vars[i].name;
        if (!*name || !memchr(name, '\0', RVN_PERSIST_NAME_CAP)) { rvn_script_vm_free(&tmp); return RVN_PERSIST_ERR_ARG; }
        enum rvn_script_err err = rvn_script_vm_set_var(&tmp, name, snap->vars[i].value);
        if (err) { rvn_script_vm_free(&tmp); return err == RVN_SCRIPT_ERR_NOMEM ? RVN_PERSIST_ERR_OOM : RVN_PERSIST_ERR_ARG; }
    }
    struct rvn_script_var *old_vars = vm->vars; vm->vars = tmp.vars; tmp.vars = old_vars;
    vm->var_count = tmp.var_count; vm->var_cap = tmp.var_cap; free(tmp.vars);
    return RVN_PERSIST_OK;
}

static void hash_bounded_str(struct rvn_hash *h, const char *s, size_t cap) {
    const char *end = memchr(s, '\0', cap);
    size_t len = end ? (size_t)(end - s) : cap;
    rvn_hash_u32(h, (uint32_t)len);
    rvn_hash_bytes(h, s, len);
}

void rvn_persist_snapshot_hash(const struct rvn_persist_snapshot *snap, struct rvn_hash *h) {
    if (!snap || !h) return;
    rvn_hash_u32(h, snap->version);
    rvn_hash_u64(h, snap->rng_seed);
    rvn_hash_u64(h, snap->sim_tick);
    hash_bounded_str(h, snap->module_name, sizeof snap->module_name);
    hash_bounded_str(h, snap->hero_name, sizeof snap->hero_name);
    rvn_hash_u32(h, (uint32_t)snap->level_id);
    rvn_hash_u32(h, (uint32_t)snap->pos_x); rvn_hash_u32(h, (uint32_t)snap->pos_y); rvn_hash_u32(h, (uint32_t)snap->pos_z);
    rvn_hash_u32(h, snap->facing);
    rvn_hash_u32(h, (uint32_t)snap->hp); rvn_hash_u32(h, (uint32_t)snap->max_hp);
    rvn_hash_u32(h, (uint32_t)snap->mana); rvn_hash_u32(h, (uint32_t)snap->max_mana);
    rvn_hash_u32(h, (uint32_t)snap->stamina); rvn_hash_u32(h, (uint32_t)snap->max_stamina);
    rvn_hash_u32(h, (uint32_t)snap->xp); rvn_hash_u32(h, (uint32_t)snap->char_level); rvn_hash_u32(h, (uint32_t)snap->gold);
    for (size_t i = 0; i < 6; ++i) rvn_hash_u32(h, (uint32_t)snap->stats[i]);
    for (size_t i = 0; i < 11; ++i) rvn_hash_u32(h, (uint32_t)snap->skills[i]);
    uint32_t ic = snap->item_count <= RVN_PERSIST_MAX_ITEMS ? snap->item_count : RVN_PERSIST_MAX_ITEMS;
    rvn_hash_u32(h, ic);
    for (uint32_t i = 0; i < ic; ++i) {
        const struct rvn_persist_item *item = &snap->items[i];
        rvn_hash_u32(h, (uint32_t)item->class_id); rvn_hash_u32(h, (uint32_t)item->type_id);
        rvn_hash_u32(h, (uint32_t)item->quantity);
        rvn_hash_u32(h, item->equipped); rvn_hash_u32(h, item->slot); rvn_hash_u32(h, item->reserved);
    }
    uint32_t vc = snap->vars ? snap->var_count : 0;
    rvn_hash_u32(h, vc);
    for (uint32_t i = 0; i < vc; ++i) {
        hash_bounded_str(h, snap->vars[i].name, sizeof snap->vars[i].name);
        rvn_hash_u32(h, (uint32_t)snap->vars[i].value);
    }
}

uint64_t rvn_persist_snapshot_digest(const struct rvn_persist_snapshot *snap) {
    struct rvn_hash h;
    rvn_hash_init(&h);
    rvn_persist_snapshot_hash(snap, &h);
    return rvn_hash_digest(&h);
}

#define RVN_PERSIST_HDR_BYTES 284u
static void put_u16(uint8_t **p, uint16_t v) {
    *(*p)++ = (uint8_t)v;
    *(*p)++ = (uint8_t)(v >> 8);
}
static void put_u32(uint8_t **p, uint32_t v) {
    put_u16(p, (uint16_t)v); put_u16(p, (uint16_t)(v >> 16));
}
static void put_u64(uint8_t **p, uint64_t v) {
    put_u32(p, (uint32_t)v); put_u32(p, (uint32_t)(v >> 32));
}
static uint64_t payload_checksum(const uint8_t *buf, size_t len) {
    struct rvn_hash h;
    rvn_hash_init(&h);
    rvn_hash_bytes(&h, buf, len);
    return rvn_hash_digest(&h);
}
enum rvn_persist_err rvn_persist_snapshot_encode(const struct rvn_persist_snapshot *snap, uint8_t **out_buf, size_t *out_len) {
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;
    if (!snap || !out_buf || !out_len || (snap->var_count && !snap->vars)) return RVN_PERSIST_ERR_ARG;
    if (snap->version != RVN_PERSIST_VERSION) return RVN_PERSIST_ERR_FORMAT;
    if (snap->item_count > RVN_PERSIST_MAX_ITEMS || snap->var_count > RVN_PERSIST_MAX_VARS) return RVN_PERSIST_ERR_LIMIT;
    const char *module_end = memchr(snap->module_name, '\0', RVN_PERSIST_NAME_CAP);
    const char *hero_end = memchr(snap->hero_name, '\0', RVN_PERSIST_NAME_CAP);
    if (!module_end || !hero_end) return RVN_PERSIST_ERR_FORMAT;
    size_t total = RVN_PERSIST_HDR_BYTES + 8u + (size_t)snap->item_count * 12u;
    for (uint32_t i = 0; i < snap->var_count; ++i) {
        const char *name = snap->vars[i].name;
        const char *end = memchr(name, '\0', RVN_PERSIST_NAME_CAP);
        if (!end || end == name) return RVN_PERSIST_ERR_ARG;
        total += 5u + (size_t)(end - name);
    }
    if (total > RVN_PERSIST_MAX_BYTES) return RVN_PERSIST_ERR_LIMIT;
    uint8_t *buf = calloc(1, total), *p = buf;
    if (!buf) return RVN_PERSIST_ERR_OOM;
    put_u32(&p, RVN_PERSIST_MAGIC); put_u32(&p, snap->version);
    put_u64(&p, snap->rng_seed); put_u64(&p, snap->sim_tick);
    memcpy(p, snap->module_name, (size_t)(module_end - snap->module_name)); p += RVN_PERSIST_NAME_CAP;
    memcpy(p, snap->hero_name, (size_t)(hero_end - snap->hero_name)); p += RVN_PERSIST_NAME_CAP;
    put_u32(&p, (uint32_t)snap->level_id); put_u32(&p, (uint32_t)snap->pos_x);
    put_u32(&p, (uint32_t)snap->pos_y); put_u32(&p, (uint32_t)snap->pos_z);
    *p = snap->facing; p += 4;
    const int32_t vitals[] = {snap->hp, snap->max_hp, snap->mana, snap->max_mana, snap->stamina, snap->max_stamina, snap->xp, snap->char_level, snap->gold};
    for (size_t i = 0; i < sizeof vitals / sizeof vitals[0]; ++i) put_u32(&p, (uint32_t)vitals[i]);
    for (size_t i = 0; i < 6; ++i) put_u32(&p, (uint32_t)snap->stats[i]);
    for (size_t i = 0; i < 11; ++i) put_u32(&p, (uint32_t)snap->skills[i]);
    put_u32(&p, snap->item_count); put_u32(&p, snap->var_count);
    for (uint32_t i = 0; i < snap->item_count; ++i) { const struct rvn_persist_item *item = &snap->items[i]; put_u16(&p, item->class_id); put_u16(&p, item->type_id); put_u32(&p, item->quantity); *p++ = item->equipped; *p++ = item->slot; put_u16(&p, item->reserved); }
    for (uint32_t i = 0; i < snap->var_count; ++i) { size_t n = strlen(snap->vars[i].name); *p++ = (uint8_t)n; memcpy(p, snap->vars[i].name, n); p += n; put_u32(&p, (uint32_t)snap->vars[i].value); }
    put_u64(&p, payload_checksum(buf, total - 8u));
    *out_buf = buf; *out_len = total;
    return RVN_PERSIST_OK;
}

static uint16_t get_u16(const uint8_t **p) { uint16_t lo = *(*p)++; return (uint16_t)(lo | ((uint16_t)*(*p)++ << 8)); }
static uint32_t get_u32(const uint8_t **p) { uint32_t lo = get_u16(p); return lo | ((uint32_t)get_u16(p) << 16); }
static uint64_t get_u64(const uint8_t **p) { uint64_t lo = get_u32(p); return lo | ((uint64_t)get_u32(p) << 32); }

enum rvn_persist_err rvn_persist_snapshot_decode(const uint8_t *buf, size_t len, struct rvn_persist_snapshot *out) {
    if (!buf || !out) return RVN_PERSIST_ERR_ARG;
    if (len > RVN_PERSIST_MAX_BYTES) return RVN_PERSIST_ERR_LIMIT;
    if (len < RVN_PERSIST_HDR_BYTES + 8u) return RVN_PERSIST_ERR_FORMAT;
    const uint8_t *p = buf, *end = buf + len - 8u, *checksum = end;
    struct rvn_persist_snapshot tmp = {0};
    uint32_t magic = get_u32(&p); tmp.version = get_u32(&p);
    if (magic != RVN_PERSIST_MAGIC || tmp.version != RVN_PERSIST_VERSION) return RVN_PERSIST_ERR_FORMAT;
    if (payload_checksum(buf, len - 8u) != get_u64(&checksum)) return RVN_PERSIST_ERR_CHECKSUM;
    tmp.rng_seed = get_u64(&p); tmp.sim_tick = get_u64(&p);
    memcpy(tmp.module_name, p, RVN_PERSIST_NAME_CAP); p += RVN_PERSIST_NAME_CAP; memcpy(tmp.hero_name, p, RVN_PERSIST_NAME_CAP); p += RVN_PERSIST_NAME_CAP;
    if (!memchr(tmp.module_name, 0, RVN_PERSIST_NAME_CAP) || !memchr(tmp.hero_name, 0, RVN_PERSIST_NAME_CAP)) return RVN_PERSIST_ERR_FORMAT;
    tmp.level_id = (int32_t)get_u32(&p); tmp.pos_x = (int32_t)get_u32(&p); tmp.pos_y = (int32_t)get_u32(&p); tmp.pos_z = (int32_t)get_u32(&p);
    tmp.facing = *p; p += 4;
    int32_t *vitals[] = {&tmp.hp, &tmp.max_hp, &tmp.mana, &tmp.max_mana, &tmp.stamina, &tmp.max_stamina, &tmp.xp, &tmp.char_level, &tmp.gold};
    for (size_t i = 0; i < sizeof vitals / sizeof vitals[0]; ++i) *vitals[i] = (int32_t)get_u32(&p);
    for (size_t i = 0; i < 6; ++i) tmp.stats[i] = (int32_t)get_u32(&p);
    for (size_t i = 0; i < 11; ++i) tmp.skills[i] = (int32_t)get_u32(&p);
    tmp.item_count = get_u32(&p); tmp.var_count = get_u32(&p);
    if (tmp.item_count > RVN_PERSIST_MAX_ITEMS || tmp.var_count > RVN_PERSIST_MAX_VARS) return RVN_PERSIST_ERR_LIMIT;
    if ((size_t)(end - p) < (size_t)tmp.item_count * 12u) return RVN_PERSIST_ERR_FORMAT;
    for (uint32_t i = 0; i < tmp.item_count; ++i) {
        struct rvn_persist_item *item = &tmp.items[i];
        item->class_id = get_u16(&p); item->type_id = get_u16(&p); item->quantity = get_u32(&p);
        item->equipped = *p++; item->slot = *p++; item->reserved = get_u16(&p);
    }
    if (tmp.var_count && !(tmp.vars = calloc(tmp.var_count, sizeof *tmp.vars))) return RVN_PERSIST_ERR_OOM;
    for (uint32_t i = 0; i < tmp.var_count; ++i) {
        if (p == end) goto bad_format;
        size_t n = *p++;
        if (!n || n >= RVN_PERSIST_NAME_CAP || (size_t)(end - p) < n + 4u || memchr(p, 0, n)) goto bad_format;
        memcpy(tmp.vars[i].name, p, n); p += n; tmp.vars[i].value = (int32_t)get_u32(&p);
    }
    if (p != end) goto bad_format;
    rvn_persist_snapshot_free(out); *out = tmp; return RVN_PERSIST_OK;
bad_format:
    rvn_persist_snapshot_free(&tmp); return RVN_PERSIST_ERR_FORMAT;
}

enum rvn_persist_err rvn_persist_snapshot_load_file(const char *path, struct rvn_persist_snapshot *out) {
    if (!out) return RVN_PERSIST_ERR_ARG;
    uint8_t *buf = NULL; size_t len = 0;
    enum rvn_persist_err err = read_bounded_file(path, RVN_PERSIST_MAX_BYTES, &buf, &len);
    if (err == RVN_PERSIST_OK) err = rvn_persist_snapshot_decode(buf, len, out);
    free(buf); return err;
}
enum rvn_persist_err rvn_persist_snapshot_save_file(const char *path, const struct rvn_persist_snapshot *snap) {
    uint8_t *buf = NULL; size_t len = 0;
    enum rvn_persist_err err = rvn_persist_snapshot_encode(snap, &buf, &len);
    if (err == RVN_PERSIST_OK) err = write_atomic_verified(path, buf, len);
    free(buf); return err;
}

enum rvn_persist_err rvn_persist_sav_load_file(const char *path, struct rvn_sav *out) {
    if (!out) return RVN_PERSIST_ERR_ARG;
    uint8_t *buf = NULL; size_t len = 0;
    enum rvn_persist_err err = read_bounded_file(path, RVN_SAVE_MAX_BYTES, &buf, &len);
    if (err != RVN_PERSIST_OK) return err;
    struct rvn_sav parsed; rvn_sav_init(&parsed);
    err = map_save_err(rvn_sav_parse(buf, len, &parsed));
    free(buf);
    if (err == RVN_PERSIST_OK) { rvn_sav_free(out); *out = parsed; }
    else rvn_sav_free(&parsed);
    return err;
}

enum rvn_persist_err rvn_persist_sav_save_file(const char *path, const struct rvn_sav *sav) {
    uint8_t *buf = NULL; size_t len = 0;
    enum rvn_persist_err err = map_save_err(rvn_sav_write(sav, &buf, &len));
    if (err == RVN_PERSIST_OK) err = write_atomic_verified(path, buf, len);
    free(buf); return err;
}

enum rvn_persist_err rvn_persist_chr_load_file(const char *path, struct rvn_chr *out) {
    if (!out) return RVN_PERSIST_ERR_ARG;
    uint8_t *buf = NULL; size_t len = 0;
    enum rvn_persist_err err = read_bounded_file(path, RVN_SAVE_MAX_BYTES, &buf, &len);
    if (err != RVN_PERSIST_OK) return err;
    struct rvn_chr parsed; rvn_chr_init(&parsed);
    err = map_save_err(rvn_chr_parse(buf, len, &parsed));
    free(buf);
    if (err == RVN_PERSIST_OK) { rvn_chr_free(out); *out = parsed; }
    else rvn_chr_free(&parsed);
    return err;
}

enum rvn_persist_err rvn_persist_chr_save_file(const char *path, const struct rvn_chr *chr) {
    uint8_t *buf = NULL; size_t len = 0;
    enum rvn_persist_err err = map_save_err(rvn_chr_write(chr, &buf, &len));
    if (err == RVN_PERSIST_OK) err = write_atomic_verified(path, buf, len);
    free(buf); return err;
}
