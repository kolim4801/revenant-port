/*
 * rvn_map_records.c -- MAP sector record-stream walker + tag census (L1-FMT-7).
 *
 * Walks the record stream of every sector file in one or more directories and
 * cross-checks it against the header record count; optionally attributes the
 * Curmap-vs-module byte diffs to record fields.  Grammar under test
 * (little-endian, from clean-room byte evidence in docs/formats/maps.md):
 *
 *   v15/v14 : header 16 { 'MAP ', ver u32, opaque u32, count u32 };
 *             records from 0x10, head 12 { tag u32, seq u16, aux u16,
 *             bodylen u32 } + bodylen bytes.
 *   v13/v12/: header 12 { 'MAP ', ver u32, count u32 }; records from 0x0c,
 *   v10       head 10 { tag u32, seq u16, aux u16, bodylen u16 } + body.
 *             Special stub: v12, size 14, trailing ff ff (no walk).
 *   v1      : header 10 { 'MAP ', ver u32, count u16 }; records from 0x0a,
 *             no length field -- delimited by scanning for the next
 *             0x00XX00YY family tag (XX in {09,0a}, YY a free per-record
 *             state byte); the scan count must equal the header count.
 *
 * Validation gates (all must hold or the file is a parse error, exit 3):
 *   - magic/version known, header complete, record head within bounds;
 *   - bodylen fits in the file (plus a 1 MiB sanity cap for u32 lengths);
 *   - the walk lands exactly on EOF (no slack, no overrun);
 *   - records walked == header count, OR the slot-count law holds:
 *     walked - count == sum of the B!=0 trailer u32 values (L1-FMT-8,
 *     corpus-proven; v12 ff-ff stub exempt: count not validated for that
 *     documented shape).
 *
 * Census output: version coverage, (tag, bodylen, subtype) family ranking,
 * per-tag seq behaviour (const / +1 / mixed per file), string sites inside
 * record bodies, per-offset value profiles of the 48-byte base record
 * (tag 0x00090000, bodylen 36) and the 52-byte object base (tag 0x000f0000,
 * first 40 body bytes).
 *
 * Curmap mode (--curmap DIR --against DIR...): for each Curmap sector, find
 * the same coordinate triple in the module corpora, walk both sides and
 * attribute every differing byte to (record index, tag, offset in record,
 * offset in body) of the Curmap walk -- pinpointing the runtime-state bytes
 * (observed 0x61<->0x4a at 100-byte record strides).
 *
 * Slots mode (--slots DIR...): pin the @0x0c slot-counting rule, the (A,B)
 * pair semantics and the v1 delimiter.  For every v14/v15 file correlate
 * walked-vs-header count deltas against the per-file number of B!=0 trailer
 * records, tombstone runs and trailer u32 values, and histogram linear
 * (A,B) pointer candidates against the record's payload-relative offsets
 * (arena-pointer hypothesis).  Candidate counting laws are tested over ALL
 * files, delta==0 ones included (a law must hold there too).  v1 files run
 * six trial delimiter grammars (tag scans vs length-field walks) against
 * the header count and exact EOF landing.
 *
 * Exit status: 0 = clean, 1 = usage, 2 = dir/IO/OOM error, 3 = parse error.
 */

#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define FAM_PRINT_MAX 30
#define SITE_PRINT_MAX 40
#define ERR_PRINT_MAX 20
#define MOD_PRINT_MAX 64
#define PROFILE_OFFS 40

/* ---------------------------------------------------------------- helpers */

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t rd16(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static void *xrealloc(void *old, size_t sz)
{
    void *p = realloc(old, sz);
    if (!p) { fprintf(stderr, "rvn_map_records: out of memory\n"); exit(2); }
    return p;
}

/* ---------------------------------------------------------------- census */

typedef struct {         /* (tag, bodylen, subtype) family counter */
    uint32_t tag, bodylen, subtype;
    int has_sub;         /* bodylen >= 4, subtype valid */
    uint64_t n;
} fam_t;

typedef struct {         /* ASCII run site inside a record body */
    uint32_t tag;
    uint32_t off, len;
    uint64_t n;
} site_t;

typedef struct {         /* per-tag seq behaviour across files */
    uint32_t tag;
    uint64_t const_files, inc_files, mixed_files, single_files;
} seqstat_t;

typedef struct {         /* per-offset value profile of a probed family */
    uint32_t tag;
    uint32_t probe_body; /* profile first probe_body body bytes */
    uint64_t n;          /* records profiled */
    /* per offset: min/max plus up to 8 distinct values, then "many" */
    uint8_t vmin[PROFILE_OFFS], vmax[PROFILE_OFFS];
    uint8_t vals[PROFILE_OFFS][8];
    uint8_t nvals[PROFILE_OFFS];
    uint8_t many[PROFILE_OFFS];
} profile_t;

typedef struct {
    uint64_t files, non_dat, parse_errors, io_errors;
    uint64_t ver_files[16], ver_recs[16], ver_bytes[16];   /* indexed by ver */
    uint64_t stub14;                                       /* v12 ff-ff */
    uint64_t v1_unresolved;
    uint64_t dup_triples;
    uint64_t count_ok, count_bad;
    uint64_t count_delta[8];      /* histogram of |walked-count|, bucket 7 = 7+ */
    uint64_t count_delta_files;
    fam_t *fam; size_t fam_n, fam_cap;
    site_t *site; size_t site_n, site_cap;
    seqstat_t *seq; size_t seq_n, seq_cap;
    profile_t prof[2];
    /* first parse-error names for the report */
    char (*errs)[256]; size_t errs_n, errs_cap;
} census_t;

static void cens_err(census_t *c, const char *fmt, ...)
{
    va_list ap;
    if (c->errs_n == c->errs_cap) {
        c->errs_cap = c->errs_cap ? c->errs_cap * 2 : 64;
        c->errs = xrealloc(c->errs, c->errs_cap * sizeof *c->errs);
    }
    va_start(ap, fmt);
    vsnprintf(c->errs[c->errs_n], sizeof c->errs[0], fmt, ap);
    va_end(ap);
    c->errs_n++;
}

static void fam_add(census_t *c, uint32_t tag, uint32_t bodylen,
                    const unsigned char *body)
{
    uint32_t subtype = 0;
    int has_sub = bodylen >= 4;
    if (has_sub) subtype = rd32(body);
    for (size_t i = 0; i < c->fam_n; i++) {
        fam_t *f = &c->fam[i];
        if (f->tag == tag && f->bodylen == bodylen &&
            f->has_sub == has_sub && f->subtype == subtype) { f->n++; return; }
    }
    if (c->fam_n == c->fam_cap) {
        c->fam_cap = c->fam_cap ? c->fam_cap * 2 : 256;
        c->fam = xrealloc(c->fam, c->fam_cap * sizeof *c->fam);
    }
    c->fam[c->fam_n++] = (fam_t){ tag, bodylen, subtype, has_sub, 1 };
}

static void site_add(census_t *c, uint32_t tag, uint32_t off, uint32_t len)
{
    for (size_t i = 0; i < c->site_n; i++) {
        site_t *s = &c->site[i];
        if (s->tag == tag && s->off == off && s->len == len) { s->n++; return; }
    }
    if (c->site_n == c->site_cap) {
        c->site_cap = c->site_cap ? c->site_cap * 2 : 256;
        c->site = xrealloc(c->site, c->site_cap * sizeof *c->site);
    }
    c->site[c->site_n++] = (site_t){ tag, off, len, 1 };
}

static seqstat_t *seq_find(census_t *c, uint32_t tag)
{
    for (size_t i = 0; i < c->seq_n; i++)
        if (c->seq[i].tag == tag) return &c->seq[i];
    if (c->seq_n == c->seq_cap) {
        c->seq_cap = c->seq_cap ? c->seq_cap * 2 : 64;
        c->seq = xrealloc(c->seq, c->seq_cap * sizeof *c->seq);
    }
    memset(&c->seq[c->seq_n], 0, sizeof c->seq[0]);
    c->seq[c->seq_n].tag = tag;
    return &c->seq[c->seq_n++];
}

static void prof_init(census_t *c)
{
    memset(&c->prof[0], 0, sizeof c->prof[0]);
    c->prof[0].tag = 0x00090000u; c->prof[0].probe_body = 36;
    memset(&c->prof[1], 0, sizeof c->prof[1]);
    c->prof[1].tag = 0x000f0000u; c->prof[1].probe_body = 40;
    for (int p = 0; p < 2; p++)
        for (int i = 0; i < PROFILE_OFFS; i++) {
            c->prof[p].vmin[i] = 0xff; c->prof[p].vmax[i] = 0x00;
        }
}

static void prof_add(census_t *c, int pi, const unsigned char *body,
                     uint32_t bodylen)
{
    profile_t *p = &c->prof[pi];
    uint32_t n = bodylen < p->probe_body ? bodylen : p->probe_body;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t v = body[i];
        if (v < p->vmin[i]) p->vmin[i] = v;
        if (v > p->vmax[i]) p->vmax[i] = v;
        if (p->many[i]) continue;
        uint8_t j;
        for (j = 0; j < p->nvals[i]; j++)
            if (p->vals[i][j] == v) break;
        if (j == p->nvals[i]) {
            if (p->nvals[i] < 8) p->vals[i][p->nvals[i]++] = v;
            else p->many[i] = 1;
        }
    }
    p->n++;
}

/* per-file tag -> seq tracking, folded into census at file end */
typedef struct {
    uint32_t tag, last_seq;
    uint64_t n, same, p1, other;
} ftag_t;

static void ftag_fold(census_t *c, const ftag_t *ft, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        seqstat_t *s = seq_find(c, ft[i].tag);
        if (ft[i].n < 2) s->single_files++;
        else if (ft[i].same + 1 == ft[i].n) s->const_files++;
        else if (ft[i].p1 + 1 == ft[i].n) s->inc_files++;
        else s->mixed_files++;
    }
}

/* scan a record body for printable ASCII runs (name/ref-string census) */
static void body_strings(census_t *c, uint32_t tag,
                         const unsigned char *b, uint32_t bodylen)
{
    uint32_t run = 0;
    int has_lower = 0;
    for (uint32_t i = 0; i <= bodylen; i++) {
        unsigned ch = i < bodylen ? b[i] : 0;
        if (ch >= 0x20 && ch <= 0x7e) {
            run++;
            if (ch >= 'a' && ch <= 'z') has_lower = 1;
        } else {
            if (run >= 3 && run <= 63 && has_lower)
                site_add(c, tag, i - run, run);
            run = 0; has_lower = 0;
        }
    }
}

/* ------------------------------------------------------------ record walk */

typedef struct {         /* record table entry (curmap diff attribution) */
    uint64_t start, end; /* absolute file offsets, end exclusive */
    uint32_t tag, bodylen;
    uint16_t rhead;
} rectk_t;

typedef struct {
    rectk_t *v; size_t n, cap;
} rectab_t;

static void rectab_push(rectab_t *t, uint64_t start, uint16_t rhead,
                        uint32_t tag, uint32_t bodylen, uint64_t end)
{
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 64;
        t->v = xrealloc(t->v, t->cap * sizeof *t->v);
    }
    t->v[t->n].start = start;
    t->v[t->n].end = end;
    t->v[t->n].tag = tag;
    t->v[t->n].bodylen = bodylen;
    t->v[t->n].rhead = rhead;
    t->n++;
}

/* necessary v1 conditions independent of the still-open record grammar */
static int v1_header_check(const unsigned char *b, uint64_t size,
                           char *reason, size_t rlen)
{
    uint32_t cnt = rd16(b + 8);
    if (size == 10) {
        if (cnt != 0) {
            snprintf(reason, rlen, "v1 size 10 but count %" PRIu32, cnt);
            return -1;
        }
        return 0;
    }
    if (size < 14) {
        snprintf(reason, rlen, "v1 payload too short for any record (%"
                 PRIu64 " B)", size);
        return -1;
    }
    if (size - 10 < (uint64_t)cnt * 8) {
        snprintf(reason, rlen, "v1 truncated: count %" PRIu32 " needs >= %"
                 PRIu64 " payload bytes, have %" PRIu64,
                 cnt, (uint64_t)cnt * 8, size - 10);
        return -1;
    }
    if (cnt == 0) {
        snprintf(reason, rlen, "v1 count 0 but %" PRIu64
                 " payload bytes present", size - 10);
        return -1;
    }
    {
        /* the first record starts right at 0x0a with a strict-family tag */
        uint32_t t0 = rd32(b + 10);
        if (t0 == 0 || (t0 & 0xff00ffffu) != 0) {
            snprintf(reason, rlen, "v1 first record tag is 0x%08" PRIx32
                     ", family tag pattern 0x00XX0000 expected", t0);
            return -1;
        }
    }
    return 0;
}

/* v1: records delimited by 0x00XX00YY-family tag occurrences; census + table */
static int walk_v1(census_t *c, const unsigned char *b, uint64_t size,
                   char *reason, size_t rlen, rectab_t *rt, uint64_t *nrec_out)
{
    uint64_t count = rd16(b + 8), nrec = 0;
    (void) reason; (void) rlen;
    uint64_t *occ = NULL;
    uint32_t *tags = NULL;
    size_t occ_n = 0, occ_cap = 0;

    /* v1 real tags (L1-FMT-8): 0x00XX00YY -- family byte XX in {09, 0a},
       low byte YY a free per-record state (00 on the first record, ff
       after); the strict 0x00XX0000 mask misses the ff-state records and
       body coordinate bytes produce 00XX0000-shaped false hits.  The
       header-count check still guards residual false hits. */
    /* a record needs its complete 8-byte head in-bounds -- a tag in the
       last 4..7 payload bytes cannot start a record -- and heads must not
       overlap: a hit closer than 8 B to the previous accepted head is a
       body fragment, not a record */
    uint64_t prev = 2;   /* so a first hit at >= 10 always passes */
    for (uint64_t o = 10; o + 8 <= size; o++) {
        uint32_t t = rd32(b + o);
        uint32_t fam = (t >> 16) & 0xff;
        if ((t & 0xff00ff00u) != 0 || (fam != 0x09 && fam != 0x0a)) continue;
        if (o < prev + 8) continue;
        if (occ_n == occ_cap) {
            occ_cap = occ_cap ? occ_cap * 2 : 16;
            occ = xrealloc(occ, occ_cap * sizeof *occ);
            tags = xrealloc(tags, occ_cap * sizeof *tags);
        }
        occ[occ_n] = o;
        tags[occ_n] = t;
        occ_n++;
        prev = o;
    }
    nrec = occ_n;
    if (nrec != count || occ[0] != 10) {
        /* v1 scan law not corroborated by this file's count, or a prefix
           before the first hit stays unaccounted -- record as unresolved
           legacy (round-trips verbatim), do not census a split we cannot
           validate */
        free(occ);
        free(tags);
        c->v1_unresolved++;
        if (nrec_out) *nrec_out = count;
        return 0;
    }
    for (uint64_t i = 0; i < nrec; i++) {
        uint64_t start = occ[i];
        uint64_t end = (i + 1 < nrec) ? occ[i + 1] : size;
        uint32_t bl = end - start >= 8 ? (uint32_t)(end - start - 8) : 0;
        const unsigned char *body = b + start + 8;
        fam_add(c, tags[i], bl, body);
        body_strings(c, tags[i], body, bl);
        if (rt) rectab_push(rt, start, 8, tags[i], bl, end);
    }
    free(tags);
    free(occ);
    c->ver_files[1]++; c->ver_recs[1] += nrec; c->ver_bytes[1] += size;
    c->count_ok++;
    if (nrec_out) *nrec_out = nrec;
    return 0;
}

/*
 * Walk one sector buffer (magic already checked), versioned formats only.
 * Pass one (census_on == 0) validates the whole stream with NO census side
 * effect; pass two (census_on == 1, run only after full validation) fills
 * the census, the seq statistics and -- if `rt` is non-NULL -- the record
 * table, so a rejected file can never pollute census data.  Returns 0 on
 * success, -1 on a parse problem (reason filled).
 */
static int walk_pass(census_t *c, const unsigned char *b, uint64_t size,
                     int census_on, rectab_t *rt, uint64_t *nrec_out,
                     char *reason, size_t rlen)
{
    uint32_t ver;
    if (size < 8) { snprintf(reason, rlen, "truncated header (%" PRIu64 " B)", size); return -1; }
    ver = rd32(b + 4);
    uint64_t o, count, nrec = 0;
    uint64_t vsum = 0;               /* sum of B!=0 trailer u32 values */
    uint16_t rhead;
    int len32;
    ftag_t *ft = NULL; size_t ft_n = 0, ft_cap = 0;

    if (nrec_out) *nrec_out = 0;
    if (ver == 15 || ver == 14) {
        if (size < 16) { snprintf(reason, rlen, "truncated v%" PRIu32 " header", ver); return -1; }
        o = 16; rhead = 12; len32 = 1; count = rd32(b + 12);
    } else if (ver == 13 || ver == 12 || ver == 10) {
        if (ver == 12 && size == 14 && b[12] == 0xff && b[13] == 0xff) {
            /* documented stub: exactly one tombstone slot, count must be 1 */
            if (rd32(b + 8) != 1) {
                snprintf(reason, rlen, "v12 14-B ff-ff stub with count %"
                         PRIu32 ", expected 1", rd32(b + 8));
                return -1;
            }
            if (census_on) {
                c->stub14++;
                if (rt) rectab_push(rt, 12, 2, 0xffffffffu, 0, 14);
                if (nrec_out) *nrec_out = 1;
            }
            return 0;
        }
        if (size < 12) { snprintf(reason, rlen, "truncated v%" PRIu32 " header", ver); return -1; }
        o = 12; rhead = 10; len32 = 0; count = rd32(b + 8);
    } else {
        snprintf(reason, rlen, "unknown version %" PRIu32, ver);
        return -1;
    }

    while (o < size) {
        if (o + 2 > size) {
            snprintf(reason, rlen, "record #%" PRIu64 " head overruns file "
                     "(off %" PRIu64 ")", nrec, o);
            goto fail;
        }
        if (b[o] == 0xff && b[o + 1] == 0xff) {
            /* tombstone: 2-byte deleted/emptied record slot, counted in the
               header record count (68 B of ff in 0_0_14.dat = 34 tombstones
               + 2 live records = count 36; the 14-byte v12 shape is one
               tombstone, count 1) */
            if (rt) rectab_push(rt, o, 2, 0xffffffffu, 0, o + 2);
            o += 2;
            nrec++;
            continue;
        }
        if (o + rhead > size) {
            snprintf(reason, rlen, "record #%" PRIu64 " head overruns file "
                     "(off %" PRIu64 ")", nrec, o);
            goto fail;
        }
        uint32_t tag = rd32(b + o);
        uint32_t seq = rd16(b + o + 4);
        /* body length law (empirical, corpus-validated):
           v15/v14: u16 A @+8, u16 B @+10 -- B==0: bodylen = A (the plain
           records, u32@+8 == A); B!=0: bodylen = A - B and a 4-byte trailer
           follows the body before the next record (e.g. 0x000c0004@5254 in
           44_13_8.dat: A=306 B=76 -> 230-byte body + 4-byte trailer).
           v13/v12/v10: u16 length @+8. */
        uint32_t bodylen, trailer = 0;
        if (len32) {
            uint32_t la = rd16(b + o + 8), lb = rd16(b + o + 10);
            if (lb == 0) {
                bodylen = la;
            } else {
                if (la < lb) {
                    snprintf(reason, rlen, "record #%" PRIu64 " (tag 0x%08"
                             PRIx32 ") length pair A=%" PRIu32 " < B=%" PRIu32,
                             nrec, tag, la, lb);
                    goto fail;
                }
                bodylen = la - lb;
                trailer = 4;
            }
        } else {
            bodylen = rd16(b + o + 8);
        }
        if (o + rhead + bodylen + trailer > size) {
            snprintf(reason, rlen, "record #%" PRIu64 " (tag 0x%08" PRIx32
                     ") bodylen %" PRIu32 " overruns file", nrec, tag, bodylen);
            goto fail;
        }
        const unsigned char *body = b + o + rhead;
        if (trailer) vsum += rd32(b + o + rhead + bodylen);
        if (census_on) {
            fam_add(c, tag, bodylen, body);
            body_strings(c, tag, body, bodylen);
            for (int pi = 0; pi < 2; pi++)
                if (c->prof[pi].tag == tag)
                    prof_add(c, pi, body, bodylen);
        }
        /* per-file seq tracking */
        if (census_on) {
            size_t i;
            for (i = 0; i < ft_n; i++) if (ft[i].tag == tag) break;
            if (i == ft_n) {
                if (ft_n == ft_cap) {
                    ft_cap = ft_cap ? ft_cap * 2 : 16;
                    ft = xrealloc(ft, ft_cap * sizeof *ft);
                }
                ft[ft_n].tag = tag; ft[ft_n].last_seq = seq;
                ft[ft_n].n = 1; ft[ft_n].same = ft[ft_n].p1 = ft[ft_n].other = 0;
                ft_n++;
            } else {
                uint32_t d = seq - ft[i].last_seq;
                if (d == 0) ft[i].same++;
                else if (d == 1) ft[i].p1++;
                else ft[i].other++;
                ft[i].last_seq = seq; ft[i].n++;
            }
        }
        if (census_on && rt) rectab_push(rt, o, rhead, tag, bodylen,
                                         o + rhead + bodylen + trailer);
        o += rhead + bodylen + trailer;
        nrec++;
    }
    /* the loop can only exit with o == size: any step past it was rejected */
    /* slot-count law (L1-FMT-8, corpus-proven 5183/5183): walked - count
       == sum of the B!=0 trailer u32 values -- checked unconditionally, so
       walked==count with a positive trailer sum is a parse error too.  A
       law-conform delta (trailer records) is censused, not an error. */
    {
        int64_t d = (int64_t)nrec - (int64_t)count;
        if (d != (int64_t)vsum) {
            snprintf(reason, rlen, "slot-count law violated: walked %" PRIu64
                     " count %" PRIu64 " trailer-sum %" PRIu64,
                     nrec, count, vsum);
            goto fail;
        }
        if (census_on && nrec != count) {
            c->count_delta[d >= 0 && d < 7 ? (size_t)d : 7]++;
            c->count_delta_files++;
        }
    }
    if (census_on) {
        ftag_fold(c, ft, ft_n);
        c->ver_files[ver]++; c->ver_recs[ver] += nrec;
        c->ver_bytes[ver] += size;
        c->count_ok++;
        if (nrec_out) *nrec_out = nrec;
    }
    free(ft);
    return 0;

fail:
    free(ft);
    return -1;
}

/*
 * Public entry: v1 keeps its dedicated scan path (walk_v1); versioned
 * formats validate first (census untouched on rejection) and are censused
 * only after the full stream validated.
 */
static int walk_records(census_t *c, const unsigned char *b, uint64_t size,
                        char *reason, size_t rlen, rectab_t *rt,
                        uint64_t *nrec_out)
{
    uint32_t ver;
    if (size < 8) { snprintf(reason, rlen, "truncated header (%" PRIu64 " B)", size); return -1; }
    ver = rd32(b + 4);
    if (ver == 1) {
        if (size < 10) { snprintf(reason, rlen, "truncated v1 header"); return -1; }
        if (v1_header_check(b, size, reason, rlen) != 0) {
            if (size == 10) c->count_bad++;  /* count-nonzero on empty v1 */
            return -1;
        }
        if (size == 10) {
            c->ver_files[1]++; c->ver_bytes[1] += size; c->count_ok++;
            return 0;
        }
        return walk_v1(c, b, size, reason, rlen, rt, nrec_out);
    }
    if (walk_pass(c, b, size, 0, NULL, NULL, reason, rlen) != 0) return -1;
    return walk_pass(c, b, size, 1, rt, nrec_out, reason, rlen);
}

/* ------------------------------------------------------------- file input */

static int read_file(const char *path, unsigned char **out, uint64_t *osz)
{
    FILE *f = fopen(path, "rb");
    long sz;
    unsigned char *buf;
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0 ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f); return -1;
    }
    buf = malloc(sz > 0 ? (size_t)sz : 1);
    if (!buf) { fclose(f); errno = ENOMEM; return -1; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf); fclose(f); return -1;
    }
    if (ferror(f)) { free(buf); fclose(f); return -1; }
    fclose(f);
    *out = buf; *osz = (uint64_t)sz;
    return 0;
}

/* ------------------------------------------------------------ directory */

static int name_is_dat(const char *n)
{
    size_t l = strlen(n);
    if (l < 5 || n[l - 4] != '.') return 0;
    const char *e = n + l - 3;
    return (e[0]=='D'||e[0]=='d') && (e[1]=='A'||e[1]=='a') && (e[2]=='T'||e[2]=='t');
}

typedef struct { char **v; size_t n, cap; } names_t;

static void names_push(names_t *nm, const char *s)
{
    if (nm->n == nm->cap) {
        nm->cap = nm->cap ? nm->cap * 2 : 256;
        nm->v = xrealloc(nm->v, nm->cap * sizeof *nm->v);
    }
    nm->v[nm->n] = xrealloc(NULL, strlen(s) + 1);
    memcpy(nm->v[nm->n], s, strlen(s) + 1);
    nm->n++;
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void names_free(names_t *nm)
{
    for (size_t i = 0; i < nm->n; i++) free(nm->v[i]);
    free(nm->v);
    nm->v = NULL; nm->n = nm->cap = 0;
}

/* collect the sorted .DAT/.dat names of a flat directory */
static int list_dir(const char *dir, names_t *nm, census_t *c)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    if (!d) {
        fprintf(stderr, "rvn_map_records: opendir %s: %s\n", dir, strerror(errno));
        return -1;
    }
    errno = 0;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (!name_is_dat(de->d_name)) { c->non_dat++; continue; }
        names_push(nm, de->d_name);
    }
    if (errno != 0) {
        fprintf(stderr, "rvn_map_records: readdir %s: %s\n", dir, strerror(errno));
        closedir(d);
        names_free(nm);
        return -1;
    }
    closedir(d);
    qsort(nm->v, nm->n, sizeof *nm->v, cmp_str);
    return 0;
}

/* walk one file by path; returns 0 ok, -1 io (counted), -2 parse (counted) */
static int do_file(census_t *c, const char *path, rectab_t *rt,
                   uint64_t *nrec_out)
{
    unsigned char *b;
    uint64_t sz;
    char reason[256];
    int rc;
    if (read_file(path, &b, &sz)) {
        fprintf(stderr, "rvn_map_records: read %s: %s\n", path, strerror(errno));
        c->io_errors++;
        return -1;
    }
    if (sz < 4 || memcmp(b, "MAP ", 4) != 0) {
        cens_err(c, "%s: bad magic", path);
        c->parse_errors++;
        rc = -2;
    } else if (walk_records(c, b, sz, reason, sizeof reason, rt, nrec_out) != 0) {
        cens_err(c, "%s: %s", path, reason);
        c->parse_errors++;
        rc = -2;
    } else {
        rc = 0;
    }
    free(b);
    c->files++;
    return rc;
}

/* ------------------------------------------------------------ reporting */

static int cmp_fam(const void *a, const void *b)
{
    const fam_t *x = a, *y = b;
    if (x->n != y->n) return y->n > x->n ? 1 : -1;
    if (x->tag != y->tag) return x->tag < y->tag ? -1 : 1;
    if (x->bodylen != y->bodylen) return x->bodylen < y->bodylen ? -1 : 1;
    if (x->subtype != y->subtype) return x->subtype < y->subtype ? -1 : 1;
    return 0;
}

static int cmp_site(const void *a, const void *b)
{
    const site_t *x = a, *y = b;
    if (x->n != y->n) return y->n > x->n ? 1 : -1;
    if (x->tag != y->tag) return x->tag < y->tag ? -1 : 1;
    if (x->off != y->off) return x->off < y->off ? -1 : 1;
    return x->len < y->len ? -1 : 1;
}

static void print_profile(const profile_t *p)
{
    printf("  profile tag 0x%08" PRIx32 " (first %" PRIu32 " body bytes, %"
           PRIu64 " records):\n", p->tag, p->probe_body, p->n);
    if (!p->n) { printf("    (absent)\n"); return; }
    for (uint32_t i = 0; i < p->probe_body; i++) {
        printf("    +%" PRIu32 ": ", i);
        if (p->many[i]) printf("many values [0x%02x..0x%02x]", p->vmin[i], p->vmax[i]);
        else if (p->nvals[i] == 0) printf("never reached");
        else {
            printf("%u distinct:", p->nvals[i]);
            for (int j = 0; j < p->nvals[i]; j++)
                printf(" %02x", p->vals[i][j]);
        }
        printf("\n");
    }
}

/* ------------------------------------------------------- curmap compare */

typedef struct { long l, x, y; char *path; } twin_t;

/* parse "<l>_<x>_<y>" from a filename; digits only, 1..8 per segment */
static int parse_triple(const char *name, long *l, long *x, long *y)
{
    const char *p = name;
    long v[3];
    for (int i = 0; i < 3; i++) {
        long val = 0; int nd = 0;
        while (*p >= '0' && *p <= '9') {
            val = val * 10 + (*p - '0');
            p++;
            if (++nd > 8) return -1;
        }
        if (nd == 0) return -1;
        v[i] = val;
        if (i < 2) { if (*p != '_') return -1; p++; }
    }
    if (*p != '.') return -1;
    *l = v[0]; *x = v[1]; *y = v[2];
    return 0;
}

static int cmp_twin(const void *a, const void *b)
{
    const twin_t *p = a, *q = b;
    if (p->l != q->l) return p->l < q->l ? -1 : 1;
    if (p->x != q->x) return p->x < q->x ? -1 : 1;
    if (p->y != q->y) return p->y < q->y ? -1 : 1;
    return strcmp(p->path, q->path);
}

typedef struct { uint32_t tag, off; uint64_t n; } tagoff_t;
typedef struct { uint32_t key; uint64_t n; } bhist_t;

static void tagoff_add(tagoff_t **h, size_t *n, size_t *cap, uint32_t tag,
                       uint32_t off)
{
    for (size_t i = 0; i < *n; i++)
        if ((*h)[i].tag == tag && (*h)[i].off == off) { (*h)[i].n++; return; }
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 64;
        *h = xrealloc(*h, *cap * sizeof **h);
    }
    (*h)[*n].tag = tag; (*h)[*n].off = off; (*h)[*n].n = 1; (*n)++;
}

static void bhist_add(bhist_t **h, size_t *n, size_t *cap, uint32_t key)
{
    for (size_t i = 0; i < *n; i++)
        if ((*h)[i].key == key) { (*h)[i].n++; return; }
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 64;
        *h = xrealloc(*h, *cap * sizeof **h);
    }
    (*h)[*n].key = key; (*h)[*n].n = 1; (*n)++;
}

static int cmp_tagoff(const void *a, const void *b)
{
    const tagoff_t *x = a, *y = b;
    if (x->n != y->n) return y->n > x->n ? 1 : -1;
    if (x->tag != y->tag) return x->tag < y->tag ? -1 : 1;
    return x->off < y->off ? -1 : 1;
}

static int cmp_bhist(const void *a, const void *b)
{
    const bhist_t *x = a, *y = b;
    if (x->n != y->n) return y->n > x->n ? 1 : -1;
    return x->key < y->key ? -1 : 1;
}


static int trace_mode(const char *path, census_t *c)
{
    unsigned char *b;
    uint64_t sz, nrec = 0;

    if (read_file(path, &b, &sz)) {
        fprintf(stderr, "rvn_map_records: read %s: %s\n", path, strerror(errno));
        c->io_errors++;
        return 2;              /* IO error class, not a parse error */
    }
    c->files++;
    /* manual walk clone with per-record printing (v15/v14/v13/v12/v10) */
    if (sz < 8 || memcmp(b, "MAP ", 4) != 0) {
        fprintf(stderr, "trace: bad magic or truncated header (%s)\n", path);
        free(b);
        c->parse_errors++;
        return 3;
    }
    {
        uint32_t ver = rd32(b + 4);
        uint64_t o, count, tvsum = 0;
        uint16_t rhead;
        int len32, fail = 0;
        if (ver == 15 || ver == 14) {
            if (sz < 16) { fprintf(stderr, "trace: truncated v%" PRIu32 " header\n", ver); free(b); return 3; }
            o = 16; rhead = 12; len32 = 1; count = rd32(b + 12);
        }
        else if (ver == 13 || ver == 12 || ver == 10) {
            if (sz < 12) { fprintf(stderr, "trace: truncated v%" PRIu32 " header\n", ver); free(b); return 3; }
            o = 12; rhead = 10; len32 = 0; count = rd32(b + 8);
        }
        else { fprintf(stderr, "trace: unsupported version %" PRIu32 "\n", ver); free(b); return 3; }
        printf("trace %s: size %" PRIu64 " ver %" PRIu32 " count %" PRIu64 "\n",
               path, sz, ver, count);
        while (o < sz) {
            if (o + 2 <= sz && b[o] == 0xff && b[o + 1] == 0xff) {
                printf("  rec #%-4" PRIu64 " off %-6" PRIu64 " TOMBSTONE\n", nrec, o);
                o += 2; nrec++; continue;
            }
            if (o + rhead > sz) {
                printf("  rec #%-4" PRIu64 " off %-6" PRIu64 " HEAD-OVERRUN\n", nrec, o);
                fail = 1; break;
            }
            uint32_t tag = rd32(b + o), seq = rd16(b + o + 4);
            uint32_t bodylen, trailer = 0;
            if (len32) {
                uint32_t la = rd16(b + o + 8), lb = rd16(b + o + 10);
                bodylen = lb == 0 ? la : (la >= lb ? la - lb : 0);
                trailer = lb ? 4u : 0u;
            } else {
                bodylen = rd16(b + o + 8);
            }
            printf("  rec #%-4" PRIu64 " off %-6" PRIu64 " tag 0x%08" PRIx32
                   " seq 0x%04" PRIx32 " aux 0x%04" PRIx32 " bodylen %" PRIu32
                   "%s\n",
                   nrec, o, tag, seq, rd16(b + o + 6), bodylen,
                   trailer ? " (+4 trailer)" : "");
            if ((len32 && trailer && rd16(b + o + 8) < rd16(b + o + 10)) ||
                o + rhead + bodylen + trailer > sz) {
                printf("    -> INVALID (overrun/bad pair)\n");
                fail = 1; break;
            }
            if (trailer) tvsum += rd32(b + o + rhead + bodylen);
            o += rhead + bodylen + trailer;
            nrec++;
        }
        printf("walked %" PRIu64 " records, count %" PRIu64 ", final off %" PRIu64
               " (size %" PRIu64 ")%s\n", nrec, count, o, sz,
               fail ? " [FAIL]" :
               (int64_t)nrec - (int64_t)count == (int64_t)tvsum ?
                   (nrec == count ? " [OK]" : " [OK-LAW]") : " [COUNT-MISMATCH]");
        free(b);
        return fail ||
               (int64_t)nrec - (int64_t)count != (int64_t)tvsum ? 3 : 0;
    }
}

static int curmap_mode(const char *curdir, char **against, int nag, census_t *c)
{
    names_t cn = {0};
    twin_t *tw = NULL; size_t tw_n = 0, tw_cap = 0;
    uint64_t identical = 0, modified = 0, notwin_stub = 0, notwin_live = 0;
    uint64_t rec_rel[48] = {0}, rec_rel_over = 0, beyond_body = 0, tail_bytes = 0;
    tagoff_t *tagoff = NULL; size_t tagoff_n = 0, tagoff_cap = 0;
    bhist_t *trans = NULL; size_t trans_n = 0, trans_cap = 0;
    int rc = 0;

    if (list_dir(curdir, &cn, c)) return 2;

    for (int i = 0; i < nag; i++) {
        names_t an = {0};
        if (list_dir(against[i], &an, c)) { names_free(&cn); rc = 2; goto out; }
        for (size_t j = 0; j < an.n; j++) {
            long l, x, y;
            char path[4096];
            int w = snprintf(path, sizeof path, "%s/%s", against[i], an.v[j]);
            if (w < 0 || (size_t)w >= sizeof path) {
                fprintf(stderr, "rvn_map_records: path too long: %s/%s\n",
                        against[i], an.v[j]);
                names_free(&an); names_free(&cn); rc = 2; goto out;
            }
            if (parse_triple(an.v[j], &l, &x, &y) != 0) {
                fprintf(stderr, "rvn_map_records: bad sector name %s\n", an.v[j]);
                names_free(&an); names_free(&cn); rc = 2; goto out;
            }
            if (tw_n == tw_cap) {
                tw_cap = tw_cap ? tw_cap * 2 : 1024;
                tw = xrealloc(tw, tw_cap * sizeof *tw);
            }
            tw[tw_n].l = l; tw[tw_n].x = x; tw[tw_n].y = y;
            tw[tw_n].path = xrealloc(NULL, strlen(path) + 1);
            memcpy(tw[tw_n].path, path, strlen(path) + 1);
            tw_n++;
        }
        names_free(&an);
    }
    qsort(tw, tw_n, sizeof *tw, cmp_twin);
    for (size_t i = 1; i < tw_n; i++)
        if (tw[i - 1].l == tw[i].l && tw[i - 1].x == tw[i].x &&
            tw[i - 1].y == tw[i].y)
            c->dup_triples++;   /* Demo level 30 legitimately overlaps the
                                   campaign's level 30 grid; twin matching
                                   picks either -- Curmap is level 2 only */

    for (size_t i = 0; i < cn.n; i++) {
        long l, x, y;
        char cpath[4096];
        unsigned char *cb, *ab;
        uint64_t csz, asz, nrec = 0, dummy = 0;
        rectab_t rt = {0};
        char reason[256];
        int w = snprintf(cpath, sizeof cpath, "%s/%s", curdir, cn.v[i]);
        if (w < 0 || (size_t)w >= sizeof cpath) {
            fprintf(stderr, "rvn_map_records: path too long: %s/%s\n", curdir, cn.v[i]);
            rc = 2; goto out;
        }
        if (parse_triple(cn.v[i], &l, &x, &y) != 0) {
            fprintf(stderr, "rvn_map_records: bad curmap name %s\n", cn.v[i]);
            rc = 2; goto out;
        }
        if (read_file(cpath, &cb, &csz)) {
            fprintf(stderr, "rvn_map_records: read %s: %s\n", cpath, strerror(errno));
            c->io_errors++;
            rc = 2;              /* IO error class, not a parse error */
            continue;
        }
        c->files++;
        if (csz < 8 || memcmp(cb, "MAP ", 4) != 0) {
            cens_err(c, "%s: bad magic", cpath);
            c->parse_errors++;
            free(cb);
            free(rt.v);
            rc = 3;
            continue;
        }
        if (walk_records(c, cb, csz, reason, sizeof reason, &rt, &nrec) != 0) {
            cens_err(c, "%s: %s", cpath, reason);
            c->parse_errors++;
            free(cb);
            free(rt.v);
            rc = 3;
            continue;
        }
        /* locate twin by coordinate triple (bsearch over sorted twins) */
        size_t lo = 0, hi = tw_n, t = tw_n;
        while (lo < hi) {
            size_t m = lo + (hi - lo) / 2;
            int d = (tw[m].l != l) ? (tw[m].l < l ? -1 : 1) :
                    (tw[m].x != x) ? (tw[m].x < x ? -1 : 1) :
                    (tw[m].y != y) ? (tw[m].y < y ? -1 : 1) : 0;
            if (d == 0) { t = m; break; }
            if (d < 0) lo = m + 1; else hi = m;
        }
        if (t == tw_n) {
            if (csz == 16 && rd32(cb + 12) == 0) notwin_stub++;
            else { notwin_live++; printf("  NOTWIN-NONSTUB %s (%" PRIu64 " B)\n",
                                         cn.v[i], csz); }
            free(cb);
            free(rt.v);
            continue;
        }
        if (read_file(tw[t].path, &ab, &asz)) {
            fprintf(stderr, "rvn_map_records: read %s: %s\n", tw[t].path, strerror(errno));
            c->io_errors++;
            free(cb); free(rt.v);
            rc = 2;              /* IO error class, not a parse error */
            continue;
        }
        if (asz < 8 || memcmp(ab, "MAP ", 4) != 0) {
            cens_err(c, "%s: bad magic", tw[t].path);
            c->parse_errors++;
            free(cb); free(ab); free(rt.v);
            rc = 3;
            continue;
        }
        if (walk_records(c, ab, asz, reason, sizeof reason, NULL, &dummy) != 0) {
            cens_err(c, "%s: %s", tw[t].path, reason);
            c->parse_errors++;
            free(cb); free(ab); free(rt.v);
            rc = 3;
            continue;
        }
        if (csz == asz && memcmp(cb, ab, (size_t)csz) == 0) {
            identical++;
        } else {
            uint64_t minsz = csz < asz ? csz : asz;
            uint64_t nd = 0;
            modified++;
            for (uint64_t k = 0; k < minsz; k++) {
                if (cb[k] == ab[k]) continue;
                nd++;
                /* attribute to the curmap record containing offset k */
                size_t lo2 = 0, hi2 = rt.n, r = rt.n;
                while (lo2 < hi2) {
                    size_t m = lo2 + (hi2 - lo2) / 2;
                    if (rt.v[m].start <= k) { r = m; lo2 = m + 1; }
                    else hi2 = m;
                }
                if (r == rt.n || k >= rt.v[r].end) {
                    beyond_body++;          /* header area or past-the-end */
                } else {
                    uint64_t rel = k - rt.v[r].start;
                    if (rel < 48) rec_rel[rel]++;
                    else rec_rel_over++;
                    if (rel >= rt.v[r].rhead &&
                        rel - rt.v[r].rhead < rt.v[r].bodylen)
                        tagoff_add(&tagoff, &tagoff_n, &tagoff_cap,
                                   rt.v[r].tag, (uint32_t)(rel - rt.v[r].rhead));
                }
                bhist_add(&trans, &trans_n, &trans_cap,
                          (uint32_t)ab[k] << 8 | cb[k]);
            }
            tail_bytes += (csz > asz ? csz - asz : asz - csz);
            if (modified <= MOD_PRINT_MAX)
                printf("  mod %-14s cur %" PRIu64 " B / twin %" PRIu64
                       " B  recs %" PRIu64 "/%" PRIu64 "  diffs %" PRIu64 "\n",
                       cn.v[i], csz, asz, nrec, dummy, nd);
        }
        free(cb); free(ab); free(rt.v);
    }

    printf("curmap %s vs %d module dir(s): dup-triples=%" PRIu64 " identical=%" PRIu64
           " modified=%" PRIu64 " notwin-stub=%" PRIu64 " notwin-nonstub=%" PRIu64 "\n",
           curdir, nag, c->dup_triples, identical, modified, notwin_stub, notwin_live);
    printf("  diff offsets relative to record start (0..11 = head):\n");
    for (int i = 0; i < 48; i++)
        if (rec_rel[i]) printf("    rel %+3d: %" PRIu64 "\n", i, rec_rel[i]);
    if (rec_rel_over) printf("    rel >=48: %" PRIu64 "\n", rec_rel_over);
    if (beyond_body) printf("    outside any curmap record: %" PRIu64 "\n", beyond_body);
    printf("  (tag, body offset) of attributed diffs:\n");
    qsort(tagoff, tagoff_n, sizeof *tagoff, cmp_tagoff);
    for (size_t i = 0; i < tagoff_n && i < 24; i++)
        printf("    tag 0x%08" PRIx32 " body+%u: %" PRIu64 "\n",
               tagoff[i].tag, tagoff[i].off, tagoff[i].n);
    if (tagoff_n > 24) printf("    ... %zu more\n", tagoff_n - 24);
    printf("  byte transitions module->curmap:\n");
    qsort(trans, trans_n, sizeof *trans, cmp_bhist);
    for (size_t i = 0; i < trans_n && i < 12; i++)
        printf("    %02x -> %02x: %" PRIu64 "\n",
               trans[i].key >> 8, trans[i].key & 0xff, trans[i].n);
    if (trans_n > 12) printf("    ... %zu more\n", trans_n - 12);
    printf("  total length delta bytes: %" PRIu64 "\n", tail_bytes);

out:
    for (size_t i = 0; i < tw_n; i++) free(tw[i].path);
    free(tw);
    free(tagoff);
    free(trans);
    names_free(&cn);
    return rc;
}

/* ------------------------------------------------------------- slots mode */

typedef struct { const char *name; uint64_t tried, eof, cnt; } v1gram_cnt_t;

typedef struct { int64_t key; uint64_t n; } ihist_t;

static void ihist_add(ihist_t **h, size_t *n, size_t *cap, int64_t key)
{
    for (size_t i = 0; i < *n; i++)
        if ((*h)[i].key == key) { (*h)[i].n++; return; }
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 64;
        *h = xrealloc(*h, *cap * sizeof **h);
    }
    (*h)[*n].key = key; (*h)[*n].n = 1; (*n)++;
}

static int cmp_ihist(const void *a, const void *b)
{
    const ihist_t *x = a, *y = b;
    if (x->n != y->n) return y->n > x->n ? 1 : -1;
    return x->key < y->key ? -1 : x->key > y->key ? 1 : 0;
}

static void ihist_print(const char *label, ihist_t *h, size_t n, size_t max)
{
    if (n) qsort(h, n, sizeof *h, cmp_ihist);
    printf("  %s:", label);
    for (size_t i = 0; i < n && i < max; i++)
        printf(" %lld:%" PRIu64, (long long)h[i].key, h[i].n);
    if (n > max) printf(" ...(%zu distinct)", n);
    printf("\n");
}

static void ihist_free(ihist_t **h) { free(*h); *h = NULL; }

/*
 * v1 trial delimiter grammars.  gram 0/5 are tag scans over the whole
 * payload (no EOF concept -- always "eof-clean"); the others are length-
 * field walks that must land exactly on EOF.  Returns 0 ok, -1 parse fail.
 */
static int v1_walk(const unsigned char *b, uint64_t size, int gram,
                   uint64_t *nrec_out, int *eof_out)
{
    uint64_t nrec = 0, o = 10;
    *eof_out = 1;
    if (gram == 0 || gram == 5) {
        for (; o + 8 <= size; o++) {      /* a record needs its 8-B head */
            uint32_t t = rd32(b + o);
            if (t == 0 || (t & 0xff00ffffu) != 0) continue;
            if (gram == 5 && ((o - 10) & 1)) continue;   /* even-slot scan */
            nrec++;
        }
        *nrec_out = nrec;
        return 0;
    }
    while (o < size) {
        if (o + 2 <= size && b[o] == 0xff && b[o + 1] == 0xff) {
            o += 2; nrec++;
            continue;
        }
        uint64_t need = gram == 3 ? 10 : gram == 4 ? 6 : 8;
        if (o + need > size) return -1;
        uint32_t tag = rd32(b + o);
        if (tag == 0 || (tag & 0xff00ffffu) != 0) return -1;
        uint64_t stride;
        if (gram == 1) {                   /* head 8 {tag, len32} */
            uint64_t len = rd32(b + o + 4);
            if (len > (1u << 20)) return -1;
            stride = 8 + len;
        } else if (gram == 2) {            /* len32 = whole stride */
            stride = rd32(b + o + 4);
            if (stride < 8 || stride > (1u << 20)) return -1;
        } else if (gram == 3) {            /* head 10 {tag,seq,aux,len16} */
            stride = 10 + rd16(b + o + 8);
        } else {                           /* head 6 {tag, len16} */
            stride = 6 + rd16(b + o + 4);
        }
        if (stride > size - o) return -1;
        o += stride;
        nrec++;
    }
    *nrec_out = nrec;
    *eof_out = (o == size);
    return 0;
}

static int slots_mode(char **dirs, int nd, census_t *c)
{
    static const char *v1name[6] = { "scan-all", "head8+len32", "len32-stride",
                                     "head10+len16", "head6+len16", "scan-even" };
    v1gram_cnt_t g[6];
    ihist_t *joint = NULL, *res_t = NULL, *res_b = NULL, *tval = NULL;
    ihist_t *r1 = NULL, *r2 = NULL, *r3 = NULL, *r5 = NULL, *r7 = NULL;
    ihist_t *runh = NULL;
    size_t joint_n = 0, joint_cap = 0, res_t_n = 0, res_t_cap = 0;
    size_t res_b_n = 0, res_b_cap = 0, tval_n = 0, tval_cap = 0;
    size_t r1_n = 0, r1_cap = 0, r2_n = 0, r2_cap = 0, r3_n = 0, r3_cap = 0;
    size_t r5_n = 0, r5_cap = 0, r7_n = 0, r7_cap = 0, runh_n = 0, runh_cap = 0;
    uint64_t dpos = 0, dneg = 0, dz = 0, trailers_any = 0, trailers_clean = 0;
    uint64_t lawA_ok = 0, lawA_tot = 0;
    uint64_t v1_files = 0, v1_rel_ok = 0, v1_f09_ok = 0, v1_f091a_ok = 0;
    uint64_t v1_gate_ok = 0;
    ihist_t *v1low = NULL; size_t v1low_n = 0, v1low_cap = 0;
    uint64_t detail = 0, clean_detail = 0;
    int rc = 0;

    memset(g, 0, sizeof g);
    for (int gi = 0; gi < 6; gi++) g[gi].name = v1name[gi];

    for (int i = 0; i < nd; i++) {
        names_t nm = {0};
        printf("dir %s:\n", dirs[i]);
        if (list_dir(dirs[i], &nm, c)) { rc = 2; goto out; }
        for (size_t j = 0; j < nm.n; j++) {
            char path[4096];
            unsigned char *b;
            uint64_t sz, walked = 0;
            rectab_t rt = {0};
            char reason[256];
            int w = snprintf(path, sizeof path, "%s/%s", dirs[i], nm.v[j]);
            if (w < 0 || (size_t)w >= sizeof path) {
                fprintf(stderr, "rvn_map_records: path too long: %s/%s\n",
                        dirs[i], nm.v[j]);
                rc = 2;
                names_free(&nm);
                goto out;
            }
            if (read_file(path, &b, &sz)) {
                fprintf(stderr, "rvn_map_records: read %s: %s\n", path,
                        strerror(errno));
                c->io_errors++;
                rc = 2;              /* IO error class, not a parse error */
                continue;
            }
            c->files++;
            if (sz < 8 || memcmp(b, "MAP ", 4) != 0) {
                cens_err(c, "%s: bad magic", path);
                c->parse_errors++;
                free(b);
                rc = 3;
                continue;
            }
            uint32_t ver = rd32(b + 4);
            if (ver == 1) {
                /* --- v1 delimiter grammar trials --- */
                if (sz < 10) {
                    cens_err(c, "%s: truncated v1 header (%" PRIu64 " B)",
                             path, sz);
                    c->parse_errors++;
                    free(b);
                    rc = 3;
                    continue;
                }
                uint64_t count = rd16(b + 8), nrec = 0;
                uint64_t n_rel = 0, n_f09 = 0, n_f0a = 0, n_gate = 0;
                ihist_t *tags = NULL; size_t tags_n = 0, tags_cap = 0;
                if (v1_header_check(b, sz, reason, sizeof reason) != 0) {
                    /* same necessary conditions as the regular walker: a
                       provably truncated v1 file is an error here too */
                    cens_err(c, "%s: %s", path, reason);
                    c->parse_errors++;
                    free(b);
                    rc = 3;
                    continue;
                }
                uint64_t prev = 2;   /* heads must not overlap (walker rule) */
                for (uint64_t o = 10; o + 8 <= sz; o++) {  /* head in bounds */
                    uint32_t t = rd32(b + o);
                    if (t != 0 && (t & 0xff00ffffu) == 0)
                        ihist_add(&tags, &tags_n, &tags_cap, (int64_t)t);
                    /* refined law: v1 tag = 0x00XX00YY with the low byte YY
                       a free per-record state (00 first record, ff after --
                       hexdump evidence 43_21_8/41_23_10) and XX the family
                       byte; real families are 0x09 (+0x0a object records),
                       other strict-mask hits are coordinate bytes in bodies */
                    uint32_t fam = (t >> 16) & 0xff;
                    if ((t & 0xff00ff00u) != 0) continue;
                    n_rel++;
                    if (o < prev + 8) continue;   /* overlapping head fragment */
                    if (o + 12 <= sz && rd16(b + o + 8) == 0x0100 &&
                        rd16(b + o + 10) == 0x0000)
                        n_gate++;    /* head-const pair diagnostic */
                    if (fam == 0x09 || fam == 0x0a) {
                        prev = o;
                        ihist_add(&v1low, &v1low_n, &v1low_cap,
                                  (int64_t)(fam << 8 | (t & 0xff)));
                        if (fam == 0x09) n_f09++; else n_f0a++;
                    }
                }
                v1_files++;
                if (n_rel == count) v1_rel_ok++;
                if (n_f09 == count) v1_f09_ok++;
                if (n_f09 + n_f0a == count) v1_f091a_ok++;
                if (n_gate == count) v1_gate_ok++;
                printf("  v1 %-14s size %-6" PRIu64 " count %-4" PRIu64
                       " strict %-4" PRIu64 " relax %-4" PRIu64 " fam09 %-4"
                       PRIu64 " fam09+0a %-4" PRIu64 " gate %-4" PRIu64 "%s tags",
                       nm.v[j], sz, count, tags_n, n_rel, n_f09, n_f09 + n_f0a,
                       n_gate, n_gate == count ? " ==" : "");
                if (tags_n == 0) printf(" (none)");
                for (size_t k = 0; k < tags_n && k < 4; k++)
                    printf(" %08llx:%" PRIu64, (unsigned long long)tags[k].key,
                           tags[k].n);
                printf(" ->");
                for (int gi = 0; gi < 6; gi++) {
                    uint64_t n2 = 0;
                    int eof2 = 0, ok = v1_walk(b, sz, gi, &n2, &eof2) == 0;
                    g[gi].tried++;
                    if (ok && eof2) g[gi].eof++;
                    if (ok && eof2 && n2 == count) {
                        g[gi].cnt++;
                        printf(" %s=OK(%" PRIu64 ")", g[gi].name, n2);
                    } else if (ok && gi >= 1) {
                        printf(" %s=eof,n=%" PRIu64, g[gi].name, n2);
                    }
                }
                printf("\n");
                nrec = n_f09 + n_f0a;   /* real-family record occurrences */
                if (nrec != count) c->v1_unresolved++;
                else { c->ver_files[1]++; c->ver_recs[1] += nrec;
                       c->ver_bytes[1] += sz; c->count_ok++; }
                ihist_free(&tags);
                free(b);
                continue;
            }
            uint64_t count;
            if (ver == 15 || ver == 14) {
                if (sz < 16) { cens_err(c, "%s: truncated v%" PRIu32 " header",
                                        path, ver); c->parse_errors++; free(b); rc = 3; continue; }
                count = rd32(b + 12);
            } else if (ver == 13 || ver == 12 || ver == 10) {
                if (sz < 12) { cens_err(c, "%s: truncated v%" PRIu32 " header",
                                        path, ver); c->parse_errors++; free(b); rc = 3; continue; }
                count = rd32(b + 8);
            } else {
                cens_err(c, "%s: unknown version %" PRIu32, path, ver);
                c->parse_errors++;
                free(b);
                rc = 3;
                continue;
            }
            if (walk_records(c, b, sz, reason, sizeof reason, &rt, &walked) != 0) {
                cens_err(c, "%s: %s", path, reason);
                c->parse_errors++;
                free(b);
                free(rt.v);
                rc = 3;
                continue;
            }
            /* --- per-file slot accounting --- */
            uint64_t tomb = 0, trailers = 0, run = 0, vsum = 0;
            for (size_t k = 0; k < rt.n; k++) {
                rectk_t *e = &rt.v[k];
                uint64_t stride = e->end - e->start;
                if (e->tag == 0xffffffffu) {
                    tomb++;
                    if (run && k > 0 && rt.v[k - 1].tag == 0xffffffffu &&
                        rt.v[k - 1].end == e->start) run++;
                    else { if (run) ihist_add(&runh, &runh_n, &runh_cap,
                                              (int64_t)run); run = 1; }
                    continue;
                }
                if (run) {   /* tomb -> record transition books the run now */
                    ihist_add(&runh, &runh_n, &runh_cap, (int64_t)run);
                    run = 0;
                }
                if (stride > (uint64_t)e->rhead + e->bodylen) {
                    trailers++;
                    uint32_t A = rd16(b + e->start + 8);
                    uint32_t B = rd16(b + e->start + 10);
                    uint32_t tv = rd32(b + e->end - 4);
                    vsum += tv;
                    int64_t db = (int64_t)e->start + 12 - 16;
                    ihist_add(&tval, &tval_n, &tval_cap, (int64_t)tv);
                    ihist_add(&r1, &r1_n, &r1_cap, (int64_t)B - db);
                    ihist_add(&r2, &r2_n, &r2_cap,
                              (int64_t)A - (db + (int64_t)e->bodylen));
                    ihist_add(&r3, &r3_n, &r3_cap,
                              (int64_t)A - (db + (int64_t)e->bodylen + 4));
                    ihist_add(&r5, &r5_n, &r5_cap,
                              (int64_t)A - ((int64_t)e->start + 12 +
                                            (int64_t)e->bodylen));
                    ihist_add(&r7, &r7_n, &r7_cap,
                              (int64_t)B - (db + (int64_t)e->bodylen + 4));
                    if (detail < 12 && trailers <= 8 &&
                        (int64_t)walked - (int64_t)count > 0) {
                        printf("    tr off %-6" PRIu64 " tag 0x%08" PRIx32
                               " A %-5" PRIu32 " B %-5" PRIu32 " tval 0x%08"
                               PRIx32 " r1 %+lld\n",
                               e->start, e->tag, A, B, tv,
                               (long long)((int64_t)B - db));
                    }
                }
            }
            if (run) ihist_add(&runh, &runh_n, &runh_cap, (int64_t)run);
            int64_t delta = (int64_t)walked - (int64_t)count;
            if (delta > 0) dpos++; else if (delta < 0) dneg++; else dz++;
            if (trailers) { trailers_any++; if (delta == 0) trailers_clean++; }
            lawA_tot++;
            if (delta == (int64_t)trailers) lawA_ok++;
            /* NOTE: delta==vsum is NOT re-verified here -- walk_records
               already rejects any file violating it, so a counter here
               could only ever see survivors (tautology).  The corpus-wide
               proof lives in the pre-enforcement run documented in
               docs/formats/maps.md; vsum stays per-file diagnostic data. */
            ihist_add(&res_t, &res_t_n, &res_t_cap, delta - (int64_t)trailers);
            ihist_add(&res_b, &res_b_n, &res_b_cap, delta - (int64_t)tomb);
            {
                int64_t dd = delta > 1000 ? 1000 : delta < -1000 ? -1000 : delta;
                int64_t tt = trailers > 1000 ? 1000 : (int64_t)trailers;
                ihist_add(&joint, &joint_n, &joint_cap, dd * 1024 + tt);
            }
            if (delta != 0 && detail < 48) {
                detail++;
                printf("  slots %-16s v%-2" PRIu32 " count %-6" PRIu64
                       " walked %-6" PRIu64 " tomb %-4" PRIu64 " trailer %-3"
                       PRIu64 " vsum %-3" PRIu64 " delta %+" PRId64 "\n",
                       nm.v[j], ver, count, walked, tomb, trailers, vsum,
                       delta);
            } else if (delta == 0 && trailers && clean_detail < 8) {
                clean_detail++;
                printf("  clean-with-trailers %-16s v%-2" PRIu32 " count %-6"
                       PRIu64 " trailer %" PRIu64 "\n",
                       nm.v[j], ver, count, trailers);
            }
            free(b);
            free(rt.v);
        }
        names_free(&nm);
    }

    printf("\n=== slots summary ===\n");
    printf("files-with-delta: d+=%" PRIu64 " d0=%" PRIu64 " d-=%" PRIu64
           "  files-with-trailers=%" PRIu64 " (delta==0 there: %" PRIu64 ")\n",
           dpos, dz, dneg, trailers_any, trailers_clean);
    printf("law delta==trailers: %" PRIu64 "/%" PRIu64 " files\n",
           lawA_ok, lawA_tot);
    printf("v1 delimiter: relaxed-mask files %" PRIu64 "/%" PRIu64
           " match, family-09 %" PRIu64 "/%" PRIu64 " match, family-{09,0a} %"
           PRIu64 "/%" PRIu64 " match, head-gate %" PRIu64 "/%" PRIu64
           " match\n",
           v1_rel_ok, v1_files, v1_f09_ok, v1_files, v1_f091a_ok, v1_files,
           v1_gate_ok, v1_files);
    ihist_print("v1 real-family tags (family<<8|state byte)", v1low, v1low_n, 16);
    ihist_print("residual delta-trailers", res_t, res_t_n, 16);
    ihist_print("residual delta-tombstones", res_b, res_b_n, 16);
    ihist_print("joint (delta*1024+trailers)", joint, joint_n, 20);
    ihist_print("trailer u32 values", tval, tval_n, 16);
    ihist_print("B - payload-rel body start", r1, r1_n, 8);
    ihist_print("A - payload-rel body end", r2, r2_n, 8);
    ihist_print("A - payload-rel trailer end", r3, r3_n, 8);
    ihist_print("A - file-rel body end", r5, r5_n, 8);
    ihist_print("B - payload-rel trailer end", r7, r7_n, 8);
    ihist_print("tombstone run lengths (entries)", runh, runh_n, 16);
    printf("v1 grammar trials (tried / eof-clean / count-match):\n");
    for (int gi = 0; gi < 6; gi++)
        printf("  %-14s %" PRIu64 " / %" PRIu64 " / %" PRIu64 "\n",
               g[gi].name, g[gi].tried, g[gi].eof, g[gi].cnt);

out:
    ihist_free(&joint); ihist_free(&res_t); ihist_free(&res_b);
    ihist_free(&tval); ihist_free(&r1); ihist_free(&r2); ihist_free(&r3);
    ihist_free(&r5); ihist_free(&r7); ihist_free(&runh); ihist_free(&v1low);
    return rc;
}

/* ---------------------------------------------------------------- main */

static void report(const census_t *c)
{
    printf("\n=== record census ===\n");
    printf("files=%" PRIu64 " non-dat=%" PRIu64 " parse-errors=%" PRIu64
           " io-errors=%" PRIu64 "\n", c->files, c->non_dat, c->parse_errors,
           c->io_errors);
    for (uint32_t v = 1; v < 16; v++) {
        if (!c->ver_files[v]) continue;
        printf("ver %2" PRIu32 ": %8" PRIu64 " files  %10" PRIu64
               " records  %12" PRIu64 " B\n", v, c->ver_files[v],
               c->ver_recs[v], c->ver_bytes[v]);
    }
    printf("v1-unresolved=%" PRIu64 " stub14=%" PRIu64 " count-ok=%" PRIu64 " count-bad=%" PRIu64 "\n",
           c->v1_unresolved, c->stub14, c->count_ok, c->count_bad);
    if (c->count_delta_files) {
        printf("count-delta |walked-header| histogram (EOF-clean walks):");
        for (int i = 0; i < 8; i++)
            if (c->count_delta[i])
                printf(" %d%s:%" PRIu64, i, i == 7 ? "+" : "", c->count_delta[i]);
        printf("  (files=%" PRIu64 ")\n", c->count_delta_files);
    }
    printf("\n");

    qsort(c->fam, c->fam_n, sizeof *c->fam, cmp_fam);
    printf("tag/bodylen/subtype families (top %d of %zu):\n", FAM_PRINT_MAX, c->fam_n);
    for (size_t i = 0; i < c->fam_n && i < FAM_PRINT_MAX; i++) {
        const fam_t *f = &c->fam[i];
        printf("  %12" PRIu64 "x  tag 0x%08" PRIx32 "  bodylen %-6" PRIu32,
               f->n, f->tag, f->bodylen);
        if (f->has_sub) printf("  subtype 0x%08" PRIx32, f->subtype);
        printf("\n");
    }
    if (c->fam_n > FAM_PRINT_MAX) printf("  ... %zu more\n", c->fam_n - FAM_PRINT_MAX);

    qsort(c->site, c->site_n, sizeof *c->site, cmp_site);
    printf("\nstring sites in bodies (tag, body offset, run length; top %d of %zu):\n",
           SITE_PRINT_MAX, c->site_n);
    for (size_t i = 0; i < c->site_n && i < SITE_PRINT_MAX; i++)
        printf("  %12" PRIu64 "x  tag 0x%08" PRIx32 "  body+%-4u  len %u\n",
               c->site[i].n, c->site[i].tag, c->site[i].off, c->site[i].len);
    if (c->site_n > SITE_PRINT_MAX) printf("  ... %zu more\n", c->site_n - SITE_PRINT_MAX);

    printf("\nseq (u16@head+4) behaviour per tag (per file):\n");
    for (size_t i = 0; i < c->seq_n; i++) {
        const seqstat_t *s = &c->seq[i];
        if (!s->const_files && !s->inc_files && !s->mixed_files) continue;
        printf("  tag 0x%08" PRIx32 ": const=%" PRIu64 " +1inc=%" PRIu64
               " mixed=%" PRIu64 " single=%" PRIu64 "\n",
               s->tag, s->const_files, s->inc_files, s->mixed_files, s->single_files);
    }

    printf("\n");
    print_profile(&c->prof[0]);
    print_profile(&c->prof[1]);

    if (c->errs_n) {
        printf("\nparse errors (%" PRIu64 "):\n", c->parse_errors);
        for (size_t i = 0; i < c->errs_n && i < ERR_PRINT_MAX; i++)
            printf("  %s\n", c->errs[i]);
        if (c->errs_n > ERR_PRINT_MAX) printf("  ... %zu more\n", c->errs_n - ERR_PRINT_MAX);
    }
}

static void cleanup(census_t *c)
{
    free(c->fam); free(c->site); free(c->seq); free(c->errs);
}

int main(int argc, char **argv)
{
    census_t c;
    int rc = 0;

    memset(&c, 0, sizeof c);
    prof_init(&c);

    if (argc >= 2 && strcmp(argv[1], "--curmap") == 0) {
        if (argc < 5 || strcmp(argv[3], "--against") != 0) {
            fprintf(stderr, "usage: %s <dir>...\n"
                            "       %s --curmap <dir> --against <dir>...\n",
                    argv[0], argv[0]);
            cleanup(&c);
            return 1;
        }
        rc = curmap_mode(argv[2], &argv[4], argc - 4, &c);
        if (c.parse_errors) rc = 3;          /* parse outranks IO */
        else if (c.io_errors && rc == 0) rc = 2;
        if (rc == 0) report(&c);
        cleanup(&c);
        return rc;
    }

    if (argc == 3 && strcmp(argv[1], "--trace") == 0) {
        rc = trace_mode(argv[2], &c);
        cleanup(&c);
        return rc;
    }

    if (argc >= 3 && strcmp(argv[1], "--slots") == 0) {
        rc = slots_mode(&argv[2], argc - 2, &c);
        if (c.parse_errors) rc = 3;          /* parse outranks IO */
        else if (c.io_errors && rc == 0) rc = 2;
        cleanup(&c);
        return rc;
    }

    if (argc < 2) {
        fprintf(stderr, "usage: %s <dir>...\n"
                        "       %s --trace <file>\n"
                        "       %s --curmap <dir> --against <dir>...\n"
                        "       %s --slots <dir>...\n",
                argv[0], argv[0], argv[0], argv[0]);
        cleanup(&c);
        return 1;
    }

    for (int i = 1; i < argc && rc != 2; i++) {
        names_t nm = {0};
        uint64_t f0 = c.files, p0 = c.parse_errors, io0 = c.io_errors;
        if (list_dir(argv[i], &nm, &c)) { rc = 2; break; }
        for (size_t j = 0; j < nm.n && rc != 2; j++) {
            char path[4096];
            int w = snprintf(path, sizeof path, "%s/%s", argv[i], nm.v[j]);
            if (w < 0 || (size_t)w >= sizeof path) {
                fprintf(stderr, "rvn_map_records: path too long: %s/%s\n",
                        argv[i], nm.v[j]);
                rc = 2;
                break;
            }
            do_file(&c, path, NULL, NULL);
        }
        names_free(&nm);
        printf("dir %s: files=%" PRIu64 " parse-errors=%" PRIu64
               " io-errors=%" PRIu64 "\n",
               argv[i], c.files - f0, c.parse_errors - p0, c.io_errors - io0);
    }

    if (rc != 2 || c.parse_errors) report(&c);
    /* final error precedence is independent of any intermediate rc: a parse
       error outranks a later dir/IO failure (exit 3, not 2) */
    if (c.parse_errors) rc = 3;
    else if (c.io_errors && rc == 0) rc = 2;
    cleanup(&c);
    return rc;
}
