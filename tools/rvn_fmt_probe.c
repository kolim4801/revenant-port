/* rvn_fmt_probe — L1-FMT format signature prober and header dumper.
 *
 * Clean-room tool (notes basis for the docs/formats notes): reads owner-copy files,
 * identifies the family by signature and prints observed header fields plus a
 * small structured census for ZIP-based archives (entry count, compression
 * method histogram, extension histogram). No game code or third-party schemas
 * are used; every printed field is derived from the bytes in front of us.
 *
 * Build: gcc -O2 -Wall -Wextra -std=c11 -o rvn_fmt_probe rvn_fmt_probe.c
 * Usage: rvn_fmt_probe FILE [FILE...]
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24);
}

static int read_all(const char *path, uint8_t **buf, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "rvn_fmt_probe: open %s failed\n", path); return -1; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long n = ftell(f);
    if (n < 0) { fclose(f); return -1; }
    rewind(f);
    *buf = malloc(n ? (size_t)n : 1);
    if (!*buf) { fclose(f); return -1; }
    if (n && fread(*buf, 1, (size_t)n, f) != (size_t)n) { free(*buf); fclose(f); return -1; }
    fclose(f);
    *len = (size_t)n;
    return 0;
}

/* Print n bytes starting at off; caller guarantees off + n <= len. */
static void hexdump(const uint8_t *p, size_t off, size_t n)
{
    for (size_t i = 0; i < n; i += 16) {
        printf("  %08zx ", off + i);
        for (size_t j = 0; j < 16; j++) {
            size_t k = i + j;
            printf("%s%02x", j == 8 ? "  " : (j ? " " : ""), k < n ? p[off + k] : 0);
        }
        printf("  ");
        for (size_t j = 0; j < 16 && i + j < n; j++) {
            uint8_t c = p[off + i + j];
            putchar(c >= 0x20 && c < 0x7f ? c : '.');
        }
        putchar('\n');
    }
}

/* --- ZIP central-directory census (stored-method verification) --- */
struct extcount { char ext[12]; uint32_t n; };

static int zip_census(const uint8_t *b, size_t len)
{
    if (len < 22) { printf("  zip: too small for EOCD\n"); return -1; }
    size_t scan = len < 65557 + 22 ? len : 65557 + 22;
    size_t stop = len - scan;
    size_t eocd = (size_t)-1;
    for (size_t i = len - 22;; i--) {
        if (rd32(b + i) == 0x06054b50u) {
            /* Only trust a signature that ends exactly at file end via its comment length. */
            uint16_t clen = rd16(b + i + 20);
            if ((size_t)clen == len - i - 22) { eocd = i; break; }
        }
        if (i == stop || i == 0) break;
    }
    if (eocd == (size_t)-1) { printf("  zip: EOCD not found\n"); return -1; }
    uint16_t disks = rd16(b + eocd + 4);
    uint64_t nent = rd16(b + eocd + 10);
    uint64_t cdsize = rd32(b + eocd + 12);
    uint64_t cdoff = rd32(b + eocd + 16);
    if (nent == 0xffff || cdsize == 0xffffffffu || cdoff == 0xffffffffu || disks != 0) {
        printf("  zip: ZIP64 markers present (disk=%u nent=%llu) — needs ZIP64 walk\n",
               disks, (unsigned long long)nent);
        return -1;
    }
    if (cdoff > len || cdsize > len - cdoff || cdoff + cdsize > eocd) {
        printf("  zip: central directory bounds invalid (off=%llu size=%llu eocd=%zu len=%zu)\n",
               (unsigned long long)cdoff, (unsigned long long)cdsize, eocd, len);
        return -1;
    }
    uint32_t methods[16] = {0};
    uint32_t methods_hi = 0, exts_other = 0;
    struct extcount exts[24];
    memset(exts, 0, sizeof exts);
    size_t next = 0;
    uint64_t uncomp = 0, files = 0, dirs = 0;
    int broke = 0;
    uint64_t e;
    size_t cd_end = (size_t)(cdoff + cdsize);
    size_t p = (size_t)cdoff;
    for (e = 0; e < nent; e++) {
        if (p > cd_end || cd_end - p < 46 || rd32(b + p) != 0x02014b50u) { printf("  zip: cd walk broke at entry %llu\n", (unsigned long long)e); broke = 1; break; }
        uint16_t meth = rd16(b + p + 10);
        uint32_t usize = rd32(b + p + 24);
        uint16_t nlen = rd16(b + p + 28), elen = rd16(b + p + 30), clen = rd16(b + p + 32);
        if (cd_end - p - 46 < (size_t)nlen + elen + clen) { printf("  zip: truncated entry %llu\n", (unsigned long long)e); broke = 1; break; }
        const uint8_t *name = b + p + 46;
        if (meth < 16) methods[meth]++; else methods_hi++;
        uncomp += usize;
        if (nlen && name[nlen - 1] == '/') dirs++; else files++;
        if (nlen && name[nlen - 1] != '/') {
            const char *dot = NULL;
            for (uint16_t i = 0; i < nlen; i++) {
                if (name[i] == '/') dot = NULL; /* extension dots only count in the last path component */
                else if (name[i] == '.') dot = (const char *)name + i;
            }
            char ex[12] = "(none)";
            if (dot) { size_t k = 0; for (const char *q = dot; q < (const char *)name + nlen && k < 11; q++) ex[k++] = (char)(*q >= 'a' && *q <= 'z' ? *q - 32 : *q); ex[k] = 0; }
            int found = 0;
            for (size_t i = 0; i < next; i++) if (!strcmp(exts[i].ext, ex)) { exts[i].n++; found = 1; break; }
            if (!found && next < 24) { strcpy(exts[next].ext, ex); exts[next].n = 1; next++; }
            else if (!found) exts_other++;
        }
        p += 46 + nlen + elen + clen;
    }
    printf("  zip: declared=%llu read=%llu (%llu files, %llu dirs), cd@%llu+%llu, %llu bytes uncompressed\n",
           (unsigned long long)nent, (unsigned long long)e, (unsigned long long)files, (unsigned long long)dirs,
           (unsigned long long)cdoff, (unsigned long long)cdsize, (unsigned long long)uncomp);
    printf("  zip: methods:");
    for (int i = 0; i < 16; i++) if (methods[i]) printf(" [%d]=%u", i, methods[i]);
    if (methods_hi) printf(" [>=16]=%u", methods_hi);
    printf("\n  zip: extensions:");
    for (size_t i = 0; i < next; i++) printf(" %s=%u", exts[i].ext, exts[i].n);
    if (exts_other) printf(" (+%u further exts)", exts_other);
    putchar('\n');
    return broke ? -1 : 0;
}

/* --- CGSR resource container (i2d/i3d/ui dat observed so far) --- */
static void dump_cgsr(const uint8_t *b, size_t len)
{
    printf("  cgsr: ver16@4=%04x flags16@6=%04x len32@8=%u len32@c=%u w32@10=%u w32@14=%u w32@18=%u\n",
           rd16(b + 4), rd16(b + 6), rd32(b + 8), rd32(b + 12), rd32(b + 16), rd32(b + 20), rd32(b + 24));
    printf("  cgsr: file=%zu delta(file-len8)=%zd name@1c=\"%.16s\"\n", len, (ptrdiff_t)(len - rd32(b + 8)), b + 28);
    hexdump(b, 0, 64);
    printf("  cgsr: tail:\n");
    hexdump(b, len - 32, 32);
}

/* --- MAP sector / PLYR character --- */
static void dump_map(const uint8_t *b, size_t len)
{
    printf("  map: magic=%.4s version=%u w2=%u(0x%08x) w3=%u size=%zu %s\n",
           (const char *)b, rd32(b + 4), rd32(b + 8), rd32(b + 8), rd32(b + 12), len,
           len == 16 ? "EMPTY-STUB" : "payload");
    if (len > 16) hexdump(b, 16, len - 16 < 64 ? len - 16 : 64);
}

static void dump_plyr(const uint8_t *b, size_t len)
{
    printf("  plyr: magic=%.4s version=%u w2=%u(0x%04x) w3=%u w4=%u size=%zu\n",
           (const char *)b, rd32(b + 4), rd16(b + 8), rd16(b + 8), rd16(b + 10), rd16(b + 12), len);
    hexdump(b, 0, len < 64 ? len : 64);
}

/* --- Media headers --- */
static void dump_riff(const uint8_t *b, size_t len)
{
    printf("  riff: %.4s size=%u", (const char *)b + 8, rd32(b + 4));
    size_t p = 12;
    while (p + 8 <= len) {
        uint32_t cs = rd32(b + p + 4);
        printf(" chunk %.4s(%u)", (const char *)b + p, cs);
        if (!memcmp(b + p, "fmt ", 4) && cs >= 16 && p + 8 + 16 <= len) {
            const uint8_t *f = b + p + 8;
            printf("={tag=%u ch=%u rate=%u byterate=%u align=%u bits=%u}",
                   rd16(f), rd16(f + 2), rd32(f + 4), rd32(f + 8), rd16(f + 12), rd16(f + 14));
        }
        uint64_t adv = 8ull + cs + (cs & 1u);
        if (adv > (uint64_t)(len - p)) break;
        p += (size_t)adv;
    }
    putchar('\n');
}

static void dump_smk(const uint8_t *b, size_t len)
{
    printf("  smk: %.4s %ux%u frames=%u ms-per-frame@16=%u flags@20=0x%08x size=%zu\n",
           (const char *)b, rd32(b + 4), rd32(b + 8), rd32(b + 12), rd32(b + 16), rd32(b + 20), len);
}

static void dump_mp3(const uint8_t *b, size_t len)
{
    if (b[0] != 0xff || (b[1] & 0xe0) != 0xe0) {
        printf("  mp3: no frame sync at 0\n");
        return;
    }
    static const int sr[3][4] = {{44100,48000,32000,0},{22050,24000,16000,0},{11025,12000,8000,0}};
    int ver = (b[1] >> 3) & 3, layer = (b[1] >> 1) & 3;
    int vi = ver == 3 ? 0 : ver == 2 ? 1 : 2;
    printf("  mp3: sync=ff%02x mpeg-version-bits=%d(%s) layer-bits=%d(%s) bitrate-idx=%u sr=%u ch-mode=%s size=%zu\n",
           b[1], ver, ver == 3 ? "MPEG1" : ver == 2 ? "MPEG2" : ver == 0 ? "2.5" : "res", layer,
           layer == 1 ? "III" : layer == 2 ? "II" : "I", b[2] >> 4,
           (unsigned)sr[vi][(b[2] >> 2) & 3], (b[3] & 0xc0) == 0xc0 ? "mono" : "stereo", len);
}

static void dump_ogg(const uint8_t *b, size_t len)
{
    size_t body = 27 + b[26];
    printf("  ogg: capture=%.4s version=%u header-type=%u seg-table@26=%u size=%zu\n",
           (const char *)b, b[4], b[5], b[26], len);
    if (body + 32 <= len)
        printf("  ogg: codec-hint=\"%.32s\"\n", (const char *)b + body);
}

static void dump_bmp(const uint8_t *b, size_t len)
{
    uint32_t off = rd32(b + 10);
    printf("  bmp: %.2s filesize=%u offset=%u info-size=%u %ux%u planes=%u bpp=%u comp=%u clrused=%u size=%zu\n",
           (const char *)b, rd32(b + 2), off, rd32(b + 14), rd32(b + 18), rd32(b + 22),
           rd16(b + 26), rd16(b + 28), rd32(b + 30), rd32(b + 46), len);
    if (off >= 16 && off <= len) {
        size_t start = off - 16;
        hexdump(b, start, len - start < 32 ? len - start : 32);
    }
}

static int probe(const char *path)
{
    uint8_t *b; size_t len;
    if (read_all(path, &b, &len) != 0) return -1;
    printf("== %s (%zu bytes)\n", path, len);
    if (len < 16) { hexdump(b, 0, len); free(b); return 0; }
    if (rd32(b) == 0x04034b50u && len >= 22) {
        int zr = zip_census(b, len);
        free(b);
        return zr;
    }
    else if (rd32(b) == 0x52534743u && len >= 64) dump_cgsr(b, len);
    else if (rd32(b) == 0x2050414du && len >= 16) dump_map(b, len);
    else if (rd32(b) == 0x52594c50u && len >= 16) dump_plyr(b, len);
    else if (!memcmp(b, "RIFF", 4) && len >= 12) dump_riff(b, len);
    else if (!memcmp(b, "OggS", 4) && len >= 60) dump_ogg(b, len);
    else if (!memcmp(b, "SMK", 3) && len >= 24) dump_smk(b, len);
    else if (!memcmp(b, "BM", 2) && len >= 54) dump_bmp(b, len);
    else if (b[0] == 0xff && (b[1] & 0xe0) == 0xe0 && len >= 4) dump_mp3(b, len);
    else {
        size_t printable = 0;
        for (size_t i = 0; i < len && i < 4096; i++) if (b[i] == 9 || b[i] == 10 || b[i] == 13 || (b[i] >= 32 && b[i] < 127)) printable++;
        if (printable == (len < 4096 ? len : 4096)) {
            printf("  text: first line: ");
            for (size_t i = 0; i < len && b[i] != '\n' && i < 100; i++) putchar(b[i]);
            putchar('\n');
        } else {
            printf("  unknown: first bytes\n");
            hexdump(b, 0, len < 32 ? len : 32);
        }
    }
    free(b);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s FILE [FILE...]\n", argv[0]); return 2; }
    int rc = 0;
    for (int i = 1; i < argc; i++) if (probe(argv[i]) != 0) rc = 1;
    return rc;
}
