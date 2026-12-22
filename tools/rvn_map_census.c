/*
 * rvn_map_census — MAP sector corpus census (L1-FMT-2, docs/formats/maps.md).
 *
 * Clean-room observation tool: walks directories of `Map/<l>_<x>_<y>.DAT`
 * sector files from the owner's GOG copy and reports
 *   - header field stats (version @0x04, checksum candidate @0x08, count @0x0c),
 *   - checksum algorithm/range trials for @0x08 (CRC-32/Adler/FNV-1/1a/sum/xor
 *     over payload and filename variants),
 *   - record cadence: offsets of the recurring anchor triple
 *     (u32 0x00090000 @o, u32 36 @o+8, u32 0x04000100 @o+12), gap histogram,
 *     anchor-vs-count agreement,
 *   - grid census per level (x/y extents, negatives, holes, duplicate triples),
 *   - duplicate-payload groups: is @0x08 consistent for identical payloads?
 *
 * Curmap compare mode: `--curmap <dir> --against <dir>...` matches each cache
 * file to the same-coordinate sector and reports identical / byte-diff count.
 *
 * Read-only over its arguments; deterministic output (names sorted per dir).
 * Exit status: 0 = no parse errors, 1 = usage, 2 = dir/IO error, 3 = parse
 * errors occurred (counts reported on stderr).
 */
#define _POSIX_C_SOURCE 200809L /* strdup/strcasecmp under strict -std=c11 */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define NAME_MAX_LEN 260

typedef struct {
    char     name[NAME_MAX_LEN];
    long     lvl, x, y;
    int      have_triple;   /* filename parsed as <l>_<x>_<y> */
    int      src;           /* index of the directory this entry came from */
    uint32_t ver, chk, cnt;
    uint64_t size;
    uint64_t fnv;           /* FNV-1a-64 over payload [0x10,size) */
    uint64_t fnvf;          /* FNV-1a-64 over the WHOLE file (incl. header/trailer) */
    uint32_t crc;           /* CRC-32 over the same payload */
    uint64_t nanch;
    uint64_t first_anch;    /* offset of first anchor, or (uint64_t)-1 */
} ent_t;

typedef struct { uint64_t key; uint64_t n; } hcell_t;
typedef struct { hcell_t *c; size_t used, cap; int overflow; } hist_t;

/* ---------- hashing primitives (self-contained, no -lz) ---------- */

static uint32_t crc32_ieee(const uint8_t *p, size_t n)
{
    static uint32_t tab[256];
    static int tab_ready;
    uint32_t crc = 0xFFFFFFFFu;
    if (!tab_ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            tab[i] = c;
        }
        tab_ready = 1;
    }
    for (size_t i = 0; i < n; i++)
        crc = tab[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

static uint32_t adler32(const uint8_t *p, size_t n)
{
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; i++) {
        a = (a + p[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

static uint32_t fnv1a32(const uint8_t *p, size_t n)
{
    uint32_t h = 0x811C9DC5u;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x01000193u; }
    return h;
}

static uint32_t fnv1_32(const uint8_t *p, size_t n)
{
    uint32_t h = 0x811C9DC5u;
    for (size_t i = 0; i < n; i++) { h *= 0x01000193u; h ^= p[i]; }
    return h;
}

static uint64_t fnv1a64(const uint8_t *p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return h;
}

static uint32_t sum32(const uint8_t *p, size_t n)
{
    uint32_t s = 0;
    for (size_t i = 0; i < n; i++) s += p[i];
    return s;
}

static uint32_t xor32(const uint8_t *p, size_t n)
{
    uint32_t x = 0;
    for (size_t i = 0; i + 4 <= n; i += 4)
        x ^= (uint32_t)p[i] | ((uint32_t)p[i+1] << 8) |
             ((uint32_t)p[i+2] << 16) | ((uint32_t)p[i+3] << 24);
    if (n & 3) { /* fold the tail bytes */ 
        uint32_t t = 0; size_t off = n & ~(size_t)3;
        for (size_t i = off; i < n; i++) t |= (uint32_t)p[i] << (8 * (i - off));
        x ^= t;
    }
    return x;
}

static uint32_t rd_u32le(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

/* ---------- histograms ---------- */

static void hist_add(hist_t *h, uint64_t key)
{
    for (size_t i = 0; i < h->used; i++)
        if (h->c[i].key == key) { h->c[i].n++; return; }
    if (h->used == h->cap) {
        size_t nc = h->cap ? h->cap * 2 : 64;
        hcell_t *tmp = realloc(h->c, nc * sizeof *tmp);
        if (!tmp) { h->overflow = 1; return; } /* OOM: keep counting known keys */
        h->c = tmp;
        h->cap = nc;
    }
    h->c[h->used].key = key;
    h->c[h->used].n = 1;
    h->used++;
}

static void hist_free(hist_t *h)
{
    free(h->c);
    h->c = NULL;
    h->used = h->cap = 0;
}

static int hcell_cmp(const void *a, const void *b)
{
    const hcell_t *x = a, *y = b;
    if (x->n != y->n) return y->n > x->n ? 1 : -1;   /* count desc */
    if (x->key != y->key) return x->key > y->key ? 1 : -1; /* key asc */
    return 0;
}

static void hist_print(const char *label, hist_t *h, int top)
{
    printf("%s (%zu distinct%s):\n", label, h->used + (size_t)(h->overflow != 0),
           h->overflow ? "+, overflowed" : "");
    qsort(h->c, h->used, sizeof *h->c, hcell_cmp); /* in place; printed once */
    size_t lim = h->used < (size_t)top ? h->used : (size_t)top;
    for (size_t i = 0; i < lim; i++)
        printf("  %10" PRIu64 " : %" PRIu64 "\n", h->c[i].key, h->c[i].n);
}

/* ---------- directory scan ---------- */

static int name_cmp(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

typedef struct {
    ent_t  *e;
    size_t  n, cap;
    size_t  parse_errors;
    size_t  non_dat;      /* ignored non-.DAT entries */
    hist_t  gap;          /* deltas between consecutive anchor triples */
} corpus_t;

static int scan_dir(const char *dir, corpus_t *c, int src)
{
    DIR *d = opendir(dir);
    if (!d) { fprintf(stderr, "rvn_map_census: opendir %s: %s\n", dir, strerror(errno)); return -1; }
    char **names = NULL; size_t nn = 0, ncap = 0;
    struct dirent *de;
    errno = 0;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        size_t l = strlen(de->d_name);
        if (l < 4 || l >= NAME_MAX_LEN) continue;
        const char *ext = de->d_name + l - 4;
        if (strcasecmp(ext, ".dat") != 0) { c->non_dat++; continue; }
        if (nn == ncap) {
            ncap = ncap ? ncap * 2 : 1024;
            char **tmp = realloc(names, ncap * sizeof *tmp);
            if (!tmp) {
                for (size_t k = 0; k < nn; k++) free(names[k]);
                free(names);
                closedir(d);
                return -1;
            }
            names = tmp;
        }
        names[nn] = strdup(de->d_name);
        if (!names[nn]) {
            for (size_t k = 0; k < nn; k++) free(names[k]);
            free(names);
            closedir(d);
            return -1;
        }
        nn++;
    }
    if (errno != 0) { /* readdir failed mid-directory: corpus would be incomplete */
        fprintf(stderr, "rvn_map_census: readdir %s: %s\n", dir, strerror(errno));
        closedir(d);
        for (size_t k = 0; k < nn; k++) free(names[k]);
        free(names);
        return -1;
    }
    closedir(d);
    qsort(names, nn, sizeof *names, name_cmp);

    for (size_t i = 0; i < nn; i++) {
        char path[4096];
        int plen = snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        if (plen < 0 || (size_t)plen >= sizeof path) {
            fprintf(stderr, "path too long, skipping: %s/%s\n", dir, names[i]);
            c->parse_errors++;
            free(names[i]);
            continue;
        }
        FILE *f = fopen(path, "rb");
        if (!f) { fprintf(stderr, "open %s: %s\n", path, strerror(errno)); c->parse_errors++; free(names[i]); continue; }
        ent_t e;
        memset(&e, 0, sizeof e);
        snprintf(e.name, sizeof e.name, "%s", names[i]);
        e.first_anch = (uint64_t)-1;
        e.src = src;

        /* filename triple <l>_<x>_<y> */
        char base[NAME_MAX_LEN];
        snprintf(base, sizeof base, "%s", names[i]);
        char *dot = strrchr(base, '.');
        if (dot) *dot = 0;
        char *s1 = strchr(base, '_');
        char *s2 = s1 ? strchr(s1 + 1, '_') : NULL;
        char *s3 = s2 ? strchr(s2 + 1, '_') : NULL;
        if (s1 && s2 && !s3) {
            *s1 = *s2 = 0;
            char *end = NULL;
            /* require at least one consumed digit so `_1`/`1__2` cannot parse as 0 */
            e.lvl = strtol(base, &end, 10);
            int ok = end && end != base && *end == 0;
            if (ok) { e.x = strtol(s1 + 1, &end, 10); ok = end && end != s1 + 1 && *end == 0; }
            if (ok) { e.y = strtol(s2 + 1, &end, 10); ok = end && end != s2 + 1 && *end == 0; }
            /* sanity-bound the grid so extent arithmetic cannot overflow */
            const long GRIDLIM = 1000000L;
            ok = ok && e.lvl >= -GRIDLIM && e.lvl <= GRIDLIM &&
                     e.x >= -GRIDLIM && e.x <= GRIDLIM &&
                     e.y >= -GRIDLIM && e.y <= GRIDLIM;
            e.have_triple = ok;
        }

        uint8_t hdr[16];
        size_t got = fread(hdr, 1, 16, f);
        if (got < 12 || memcmp(hdr, "MAP ", 4) != 0) {
            fprintf(stderr, "bad header/magic: %s\n", path);
            c->parse_errors++;
            fclose(f);
            free(names[i]);
            continue;
        }
        /* versions 12/13 leave short 12/14-byte stubs (older writer generations);
           any other short file is a truncated sector -> parse error (got == size
           for files below 16 B because fread asked for 16) */
        e.ver = rd_u32le(hdr + 4);
        int short_ok = (got == 12 && e.ver == 13) || (got == 14 && e.ver == 12);
        if (got < 16 && !short_ok) {
            fprintf(stderr, "truncated sector header (%zu B, ver %u): %s\n",
                    got, e.ver, path);
            c->parse_errors++;
            fclose(f);
            free(names[i]);
            continue;
        }
        e.chk = got >= 12 ? rd_u32le(hdr + 8) : 0;
        e.cnt = got >= 16 ? rd_u32le(hdr + 12) : 0;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        e.size = (uint64_t)sz;

        /* payload into RAM (largest known sector ~37 KB; guard at 4 MB) */
        if (e.size > 16u << 20) {
            fprintf(stderr, "implausibly large sector: %s\n", path);
            c->parse_errors++;
            fclose(f);
            free(names[i]);
            continue;
        }
        size_t pay_len = e.size > 16 ? (size_t)e.size - 16 : 0;
        uint8_t *pay = malloc(pay_len ? pay_len : 1);
        uint8_t *whole = malloc(e.size ? (size_t)e.size : 1);
        if (!pay || !whole) {
            fclose(f); free(pay); free(whole);
            for (size_t k = i; k < nn; k++) free(names[k]);
            free(names);
            return -1;
        }
        fseek(f, 0, SEEK_SET);
        if (fread(whole, 1, (size_t)e.size, f) != (size_t)e.size) {
            fprintf(stderr, "short read, skipping: %s\n", path);
            c->parse_errors++;
            fclose(f);
            free(pay); free(whole); free(names[i]);
            continue;
        }
        fclose(f);
        if (pay_len) memcpy(pay, whole + 16, pay_len);
        e.fnv = fnv1a64(pay, pay_len);
        e.fnvf = fnv1a64(whole, (size_t)e.size);
        e.crc = crc32_ieee(pay, pay_len);

        /* anchor triple scan: u32@o==0x00090000, u32@o+8==36, u32@o+12==0x04000100
           (no cap: every anchor counts, gaps feed the histogram directly) */
        uint64_t prev_anch = (uint64_t)-1;
        for (size_t o = 0; o + 16 <= pay_len; o++) {
            if (rd_u32le(pay + o) == 0x00090000u &&
                rd_u32le(pay + o + 8) == 36u &&
                rd_u32le(pay + o + 12) == 0x04000100u) {
                if (e.first_anch == (uint64_t)-1) e.first_anch = o + 16; /* file-relative */
                if (prev_anch != (uint64_t)-1) hist_add(&c->gap, o - prev_anch);
                prev_anch = o;
                e.nanch++;
            }
        }
        free(pay);
        free(whole);
        free(names[i]);

        if (c->n == c->cap) {
            c->cap = c->cap ? c->cap * 2 : 4096;
            ent_t *tmp = realloc(c->e, c->cap * sizeof *tmp);
            if (!tmp) {
                for (size_t k = i + 1; k < nn; k++) free(names[k]);
                free(names);
                return -1; /* old c->e block stays valid; caller frees it */
            }
            c->e = tmp;
        }
        c->e[c->n++] = e;
    }
    free(names);
    return 0;
}

/* ---------- census report over one corpus ---------- */

static void census(const char *label, corpus_t *c)
{
    printf("== census %s: %zu sectors ==\n", label, c->n);

    hist_t hver = {0}, hcnt_zero = {0}, hfirst = {0};
    hist_t hanch_eq = {0}, hpay_per_cnt = {0};
    size_t stubs = 0, short_stubs = 0, neg = 0, dup_triples = 0;

    /* checksum trials */
    enum { NALG = 8 };
    const char *algn[NALG] = { "crc32", "adler32", "fnv1a32", "fnv1_32", "fnv1a64lo", "fnv1a64hi", "sum32", "xor32" };
    uint64_t hits_file[NALG][5] = {0};   /* ranges below */
    uint64_t hits_name[NALG][2] = {0 };
    const char *rngn[5] = { "[0x10,size)", "[0x0c,size)", "[0x00,size)", "[0x00,size) chk=0", "[0x10,size) u16@0x14 zeroed" };

    /* levels table */
    typedef struct { long lvl; size_t n; long xmin, xmax, ymin, ymax; } lvl_t;
    lvl_t *lv = NULL; size_t nlv = 0;

    for (size_t i = 0; i < c->n; i++) {
        ent_t *e = &c->e[i];
        hist_add(&hver, e->ver);
        if (e->cnt == 0) hist_add(&hcnt_zero, e->size);

        if (e->size == 16) stubs++;
        if (e->size < 16) short_stubs++;

        char path[4096];
        int plen = snprintf(path, sizeof path, "%s/%s", label, e->name); /* label is dir */
        if (plen < 0 || (size_t)plen >= sizeof path) {
            fprintf(stderr, "path too long, skipping: %s/%s\n", label, e->name);
            c->parse_errors++;
            continue;
        }
        FILE *f = fopen(path, "rb");
        if (!f) { fprintf(stderr, "reopen failed: %s\n", path); c->parse_errors++; continue; }
        size_t sz = (size_t)e->size;
        uint8_t *whole = malloc(sz ? sz : 1);
        if (!whole) { fprintf(stderr, "oom: %s\n", path); c->parse_errors++; fclose(f); continue; }
        if (fread(whole, 1, sz, f) != sz) {
            fprintf(stderr, "re-read failed: %s\n", path);
            c->parse_errors++;
            free(whole); fclose(f); continue;
        }
        fclose(f);
        const uint8_t *pay = sz >= 16 ? whole + 16 : whole + sz; /* only formed in-range; pl==0 below guards deref */
        size_t pl = sz > 16 ? sz - 16 : 0;

        uint32_t r[NALG];
        /* range 0..3 share one pass each; compute lazily per range (cheap) */
        const uint8_t *rr[4]; size_t rl[4];
        rr[0] = pay;            rl[0] = pl;
        rr[1] = whole + 0x0c;   rl[1] = sz > 0x0c ? sz - 0x0c : 0;
        rr[2] = whole;          rl[2] = sz;
        rr[3] = whole;          rl[3] = sz; /* chk field zeroed below via copy */
        uint8_t *z = NULL;
        if (sz) {
            z = malloc(sz);
            if (!z) { fprintf(stderr, "oom: %s\n", path); c->parse_errors++; free(whole); continue; }
            memcpy(z, whole, sz);
            memset(z + 8, 0, 4);
        }
        uint8_t *z2 = NULL;
        if (pl >= 6) {   /* payload with u16@0x14 zeroed (record tag area) */
            z2 = malloc(pl);
            if (!z2) { fprintf(stderr, "oom: %s\n", path); c->parse_errors++; free(z); free(whole); continue; }
            memcpy(z2, pay, pl);
            memset(z2 + 4, 0, 2);
        }
        for (int a = 0; a < NALG; a++) {
            r[0] = a == 0 ? crc32_ieee(rr[0], rl[0]) : a == 1 ? adler32(rr[0], rl[0]) :
                   a == 2 ? fnv1a32(rr[0], rl[0]) : a == 3 ? fnv1_32(rr[0], rl[0]) :
                   a == 4 ? (uint32_t)fnv1a64(rr[0], rl[0]) : a == 5 ? (uint32_t)(fnv1a64(rr[0], rl[0]) >> 32) :
                   a == 6 ? sum32(rr[0], rl[0]) : xor32(rr[0], rl[0]);
            r[1] = a == 0 ? crc32_ieee(rr[1], rl[1]) : a == 1 ? adler32(rr[1], rl[1]) :
                   a == 2 ? fnv1a32(rr[1], rl[1]) : a == 3 ? fnv1_32(rr[1], rl[1]) :
                   a == 4 ? (uint32_t)fnv1a64(rr[1], rl[1]) : a == 5 ? (uint32_t)(fnv1a64(rr[1], rl[1]) >> 32) :
                   a == 6 ? sum32(rr[1], rl[1]) : xor32(rr[1], rl[1]);
            r[2] = a == 0 ? crc32_ieee(rr[2], rl[2]) : a == 1 ? adler32(rr[2], rl[2]) :
                   a == 2 ? fnv1a32(rr[2], rl[2]) : a == 3 ? fnv1_32(rr[2], rl[2]) :
                   a == 4 ? (uint32_t)fnv1a64(rr[2], rl[2]) : a == 5 ? (uint32_t)(fnv1a64(rr[2], rl[2]) >> 32) :
                   a == 6 ? sum32(rr[2], rl[2]) : xor32(rr[2], rl[2]);
            r[3] = a == 0 ? crc32_ieee(z, sz) : a == 1 ? adler32(z, sz) : a == 2 ? fnv1a32(z, sz) :
                   a == 3 ? fnv1_32(z, sz) : a == 4 ? (uint32_t)fnv1a64(z, sz) : a == 5 ? (uint32_t)(fnv1a64(z, sz) >> 32) :
                   a == 6 ? sum32(z, sz) : xor32(z, sz);
            for (int k = 0; k < 4; k++) if (r[k] == e->chk) hits_file[a][k]++;
            if (z2) {
                r[7] = a == 0 ? crc32_ieee(z2, pl) : a == 1 ? adler32(z2, pl) : a == 2 ? fnv1a32(z2, pl) :
                       a == 3 ? fnv1_32(z2, pl) : a == 4 ? (uint32_t)fnv1a64(z2, pl) : a == 5 ? (uint32_t)(fnv1a64(z2, pl) >> 32) :
                       a == 6 ? sum32(z2, pl) : xor32(z2, pl);
                if (r[7] == e->chk) hits_file[a][4]++;
            }
        }
        /* filename trials: raw and lowercase, without extension */
        char base[NAME_MAX_LEN];
        snprintf(base, sizeof base, "%s", e->name);
        char *dot = strrchr(base, '.');
        if (dot) *dot = 0;
        char low[NAME_MAX_LEN];
        for (size_t k = 0; k < sizeof low && base[k]; k++) low[k] = (char)tolower((unsigned char)base[k]);
        low[strlen(base) < sizeof low ? strlen(base) : sizeof low - 1] = 0;
        for (int a = 0; a < NALG; a++) {
            uint32_t v0 = a == 0 ? crc32_ieee((uint8_t*)base, strlen(base)) : a == 1 ? adler32((uint8_t*)base, strlen(base)) :
                          a == 2 ? fnv1a32((uint8_t*)base, strlen(base)) : a == 3 ? fnv1_32((uint8_t*)base, strlen(base)) :
                          a == 4 ? (uint32_t)fnv1a64((uint8_t*)base, strlen(base)) : a == 5 ? (uint32_t)(fnv1a64((uint8_t*)base, strlen(base)) >> 32) :
                          a == 6 ? sum32((uint8_t*)base, strlen(base)) : xor32((uint8_t*)base, strlen(base));
            uint32_t v1 = a == 0 ? crc32_ieee((uint8_t*)low, strlen(low)) : a == 1 ? adler32((uint8_t*)low, strlen(low)) :
                          a == 2 ? fnv1a32((uint8_t*)low, strlen(low)) : a == 3 ? fnv1_32((uint8_t*)low, strlen(low)) :
                          a == 4 ? (uint32_t)fnv1a64((uint8_t*)low, strlen(low)) : a == 5 ? (uint32_t)(fnv1a64((uint8_t*)low, strlen(low)) >> 32) :
                          a == 6 ? sum32((uint8_t*)low, strlen(low)) : xor32((uint8_t*)low, strlen(low));
            if (v0 == e->chk) hits_name[a][0]++;
            if (v1 == e->chk) hits_name[a][1]++;
        }
        free(z); free(z2); free(whole);

        /* anchors */
        hist_add(&hfirst, e->first_anch == (uint64_t)-1 ? 999999 : e->first_anch);
        hist_add(&hanch_eq, e->nanch == e->cnt ? 1 : e->nanch > e->cnt ? 2 : 0);
        if (e->cnt > 0 && e->size > 16) hist_add(&hpay_per_cnt, (e->size - 16) / e->cnt);

        /* grid */
        if (e->have_triple) {
            if (e->x < 0 || e->y < 0) neg++;
            lvl_t *L = NULL;
            for (size_t k = 0; k < nlv; k++) if (lv[k].lvl == e->lvl) { L = &lv[k]; break; }
            if (!L) {
                lv = realloc(lv, (nlv + 1) * sizeof *lv);
                if (!lv) { fprintf(stderr, "oom\n"); exit(2); }
                L = &lv[nlv++];
                L->lvl = e->lvl; L->n = 0; L->xmin = L->xmax = e->x; L->ymin = L->ymax = e->y;
            }
            L->n++;
            if (e->x < L->xmin) L->xmin = e->x;
            if (e->x > L->xmax) L->xmax = e->x;
            if (e->y < L->ymin) L->ymin = e->y;
            if (e->y > L->ymax) L->ymax = e->y;
        }
    }

    /* duplicate triples */
    for (size_t i = 0; i < c->n; i++) {
        if (!c->e[i].have_triple) continue;
        for (size_t j = i + 1; j < c->n; j++) {
            if (c->e[j].have_triple &&
                c->e[i].lvl == c->e[j].lvl && c->e[i].x == c->e[j].x && c->e[i].y == c->e[j].y) {
                dup_triples++;
                printf("  duplicate triple: %s vs %s\n", c->e[i].name, c->e[j].name);
            }
        }
    }

    /* duplicate payload groups: @0x08 consistency */
    size_t groups = 0, inconsistent = 0, grp_max = 0;
    uint8_t *seen = calloc(c->n ? c->n : 1, 1);
    if (!seen) { fprintf(stderr, "oom\n"); exit(2); }
    for (size_t i = 0; i < c->n; i++) {
        if (seen[i] || !c->e[i].have_triple) continue;
        size_t g = 1; int bad = 0;
        for (size_t j = i + 1; j < c->n; j++) {
            if (seen[j] || !c->e[j].have_triple) continue;
            if (c->e[i].size == c->e[j].size && c->e[i].fnv == c->e[j].fnv && c->e[i].crc == c->e[j].crc) {
                seen[j] = 1; g++;
                if (c->e[j].chk != c->e[i].chk) bad = 1;
            }
        }
        if (g > 1) { groups++; if (bad) inconsistent++; if (g > grp_max) grp_max = g; }
    }
    free(seen);

    printf("versions: "); hist_print("ver", &hver, 8);
    printf("stub sizes (cnt==0): "); hist_print("size", &hcnt_zero, 8);
    printf("stubs (16 B): %zu, short stubs (<16 B, ver<=13): %zu, negative coords: %zu, duplicate triples: %zu\n",
           stubs, short_stubs, neg, dup_triples);
    printf("first-anchor file offsets (999999 = none): "); hist_print("off", &hfirst, 8);
    printf("anchors vs count (0=fewer,1==equal,2=more): "); hist_print("rel", &hanch_eq, 4);
    printf("consecutive-anchor gaps: "); hist_print("gap", &c->gap, 12);
    printf("(size-16)/cnt top values: "); hist_print("ratio", &hpay_per_cnt, 10);
    printf("dup payload groups>1: %zu (max group %zu), @0x08 inconsistent in %zu\n", groups, grp_max, inconsistent);
    puts("checksum @0x08 trials (of file, hits):");
    for (int a = 0; a < NALG; a++) {
        printf("  %-10s", algn[a]);
        for (int k = 0; k < 5; k++) printf(" %s=%" PRIu64, rngn[k], hits_file[a][k]);
        printf(" | name=%" PRIu64 " lowname=%" PRIu64 "\n", hits_name[a][0], hits_name[a][1]);
    }

    /* levels grid */
    for (size_t k = 0; k < nlv; k++)
        for (size_t m = k + 1; m < nlv; m++)
            if (lv[m].lvl < lv[k].lvl) { lvl_t t = lv[k]; lv[k] = lv[m]; lv[m] = t; }
    printf("levels: %zu\n", nlv);
    for (size_t k = 0; k < nlv; k++) {
        long long w = (long long)lv[k].xmax - lv[k].xmin + 1;
        long long h = (long long)lv[k].ymax - lv[k].ymin + 1;
        printf("  lvl %4ld: n=%4zu x[%ld..%ld] y[%ld..%ld] bbox=%lld holes/beyond=%lld\n",
               lv[k].lvl, lv[k].n, lv[k].xmin, lv[k].xmax, lv[k].ymin, lv[k].ymax,
               w * h, w * h - (long long)lv[k].n);
    }
    free(lv);
    hist_free(&hver); hist_free(&hcnt_zero); hist_free(&hfirst);
    hist_free(&hanch_eq); hist_free(&hpay_per_cnt);
}

/* ---------- Curmap compare ---------- */

static int curmap_compare(const char *curdir, char **against, int nag)
{
    corpus_t cc = {0}, ma = {0};
    if (scan_dir(curdir, &cc, 0) != 0) { free(cc.e); hist_free(&cc.gap); return 2; }
    for (int i = 0; i < nag; i++)
        if (scan_dir(against[i], &ma, i) != 0) { free(cc.e); free(ma.e); hist_free(&cc.gap); hist_free(&ma.gap); return 2; }

    size_t ident = 0, modified = 0, nosame = 0, glob = 0, noname = 0, ioerr = 0;
    printf("== curmap %s (%zu) vs %d map dirs (%zu) ==\n", curdir, cc.n, nag, ma.n);
    for (size_t i = 0; i < cc.n; i++) {
        ent_t *e = &cc.e[i];
        if (!e->have_triple) { noname++; continue; }
        /* same-triple counterpart: prefer one equal in size AND whole-file hash
           (header, payload and any trailer bytes — i.e. byte-identical) so the
           classification cannot depend on the --against order */
        long best = -1, exact = -1;
        for (size_t j = 0; j < ma.n; j++) {
            if (!ma.e[j].have_triple) continue;
            if (ma.e[j].lvl != e->lvl || ma.e[j].x != e->x || ma.e[j].y != e->y) continue;
            if (best < 0) best = (long)j;
            if (ma.e[j].size == e->size && ma.e[j].fnvf == e->fnvf) {
                exact = (long)j;
                break; /* byte-equal candidate found; none can be more equal */
            }
        }
        if (exact >= 0) best = exact; /* byte compare below still verifies */
        char pa[4096], pb[4096];
        int palen = snprintf(pa, sizeof pa, "%s/%s", curdir, e->name);
        if (palen < 0 || (size_t)palen >= sizeof pa) {
            fprintf(stderr, "path too long: %s/%s\n", curdir, e->name);
            cc.parse_errors++;
            continue;
        }
        if (best >= 0) {
            int pblen = snprintf(pb, sizeof pb, "%s/%s", against[ma.e[best].src], ma.e[best].name);
            if (pblen < 0 || (size_t)pblen >= sizeof pb) {
                fprintf(stderr, "path too long: %s/%s\n", against[ma.e[best].src], ma.e[best].name);
                ma.parse_errors++;
                continue;
            }
            FILE *fa = fopen(pa, "rb"), *fb = fopen(pb, "rb");
            if (!fa || !fb) {
                fprintf(stderr, "open failed comparing %s\n", e->name);
                ioerr++;
                if (fa) fclose(fa);
                if (fb) fclose(fb);
                continue;
            }
            int chi = 0, a, b; uint64_t pos = 0;
            while ((a = fgetc(fa)) == (b = fgetc(fb)) && a != EOF) pos++;
            if (ferror(fa) || ferror(fb)) {
                fprintf(stderr, "read error comparing %s\n", e->name);
                ioerr++;
                fclose(fa); fclose(fb);
                continue;
            }
            if (a != b) chi = 1;
            fclose(fa); fclose(fb);
            if (!chi) { ident++; printf("  identical: %s == %s\n", e->name, ma.e[best].name); }
            else {
                modified++;
                /* count differing bytes up to the longer side */
                FILE *fa2 = fopen(pa, "rb"), *fb2 = fopen(pb, "rb");
                uint64_t nd = 0, m = 0;
                int ok2 = fa2 && fb2;
                if (ok2) {
                    while (m < e->size || m < ma.e[best].size) {
                        a = fgetc(fa2); b = fgetc(fb2);
                        if (a == EOF && b == EOF) break;
                        if (a != b) nd++;
                        m++;
                    }
                    if (ferror(fa2) || ferror(fb2)) ok2 = 0;
                }
                if (fa2) fclose(fa2);
                if (fb2) fclose(fb2);
                if (!ok2) { ioerr++; fprintf(stderr, "re-open/read failed for %s\n", e->name); }
                if (ok2)
                    printf("  modified : %s vs %s (sizes %" PRIu64 "/%" PRIu64 ", %" PRIu64 " differing bytes, common prefix %" PRIu64 ")\n",
                           e->name, ma.e[best].name, e->size, ma.e[best].size, nd, pos);
                else
                    printf("  modified : %s vs %s (sizes %" PRIu64 "/%" PRIu64 ", diff-count unavailable, common prefix %" PRIu64 ")\n",
                           e->name, ma.e[best].name, e->size, ma.e[best].size, pos);
            }
            continue;
        }
        /* global payload-hash lookup */
        int found = 0;
        for (size_t j = 0; j < ma.n; j++)
            if (ma.e[j].size == e->size && ma.e[j].fnv == e->fnv && ma.e[j].crc == e->crc) {
                glob++; found = 1;
                printf("  no same-triple, payload-identical elsewhere: %s == %s/%s\n",
                       e->name, against[ma.e[j].src], ma.e[j].name);
                break;
            }
        if (!found) { nosame++; printf("  no counterpart: %s\n", e->name); }
    }
    printf("curmap summary: identical=%zu modified=%zu payload-match-elsewhere=%zu none=%zu unparsed-name=%zu\n",
           ident, modified, glob, nosame, noname);
    free(cc.e); free(ma.e);
    hist_free(&cc.gap); hist_free(&ma.gap);
    return (cc.parse_errors || ma.parse_errors || ioerr) ? 3 : 0;
}

/* ---------- main ---------- */

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <dir>...\n"
                        "       %s --curmap <curmapdir> --against <mapdir>...\n", argv[0], argv[0]);
        return 1;
    }
    if (strcmp(argv[1], "--curmap") == 0) {
        const char *cur = NULL;
        char **against = NULL; int nag = 0;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--curmap") == 0 && i + 1 < argc) cur = argv[++i];
            else if (strcmp(argv[i], "--against") == 0 && i + 1 < argc) {
                for (int j = i + 1; j < argc; j++) {
                    char **tmp = realloc(against, ((size_t)nag + 1) * sizeof *tmp);
                    if (!tmp) { free(against); fprintf(stderr, "oom\n"); return 2; }
                    against = tmp;
                    against[nag++] = argv[j];
                }
                break;
            }
        }
        if (!cur || nag == 0) { free(against); fprintf(stderr, "bad --curmap/--against usage\n"); return 1; }
        int rc = curmap_compare(cur, against, nag);
        free(against);
        return rc;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        corpus_t c = {0};
        if (scan_dir(argv[i], &c, 0) != 0) { free(c.e); hist_free(&c.gap); return 2; }
        census(argv[i], &c);
        if (c.parse_errors) rc = 3;
        fprintf(stderr, "%s: %zu entries, %zu parse errors, %zu non-.DAT skipped\n",
                argv[i], c.n, c.parse_errors, c.non_dat);
        free(c.e);
        hist_free(&c.gap);
    }
    return rc;
}
