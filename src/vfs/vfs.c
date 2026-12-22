/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include "vfs/vfs.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#if defined(__has_include)
#if __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#endif
#endif
#endif

#define ZIP_EOCD_SIZE 22u
#define ZIP_REJECTED_CACHE 64u
#define ZIP_MAX_PROBE_STEPS (4u * RVN_VFS_MAX_ENTRIES_PER_MOUNT)
#define ZIP64_LOC_SIZE 20u
#define ZIP64_EOCD_MIN 56u
#define ZIP_CD_SIZE 46u
#define ZIP_LOCAL_SIZE 30u
#define ZIP_ALLOWED_FLAGS (0x0008u | 0x0800u)

struct vfs_entry {
  struct rvn_vfs_entry_info info;
  char *key;
  const char *raw_name;
  uint32_t crc32;
  uint64_t local_off;
  uint64_t local_end;
  dev_t dev;
  ino_t ino;
  struct timespec mtime;
  struct timespec ctime;
  uint16_t raw_name_len;
  uint16_t method;
  uint16_t flags;
};

struct zip_span {
  uint64_t local_off;
  uint32_t comp;
  uint64_t cd_entry_off;
  uint64_t min_end;
  size_t entry_index;
};

struct rvn_vfs_mount {
  int fd;
  uint64_t zip_size;
  dev_t dev;
  ino_t ino;
  struct timespec mtime;
  struct timespec ctime;
  uint64_t cd_off;
  size_t count;
  size_t capacity;
  struct vfs_entry *entries;
};

const char *rvn_vfs_component(void)
{
  return "vfs";
}

const char *rvn_vfs_strerror(enum rvn_vfs_err err)
{
  static const char *const messages[] = {
    "success", "invalid argument", "I/O error", "entry not found",
    "invalid archive", "unsupported VFS feature", "invalid relative path",
    "ambiguous path", "limit exceeded", "out of memory"
  };
  return (unsigned)err < sizeof messages / sizeof *messages
    ? messages[err] : "unknown VFS error";
}

static unsigned char lower_ascii(unsigned char c)
{
  return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static int separator(unsigned char c)
{
  return c == '/' || c == '\\';
}

static enum rvn_vfs_err normalize(const char *s, size_t len, int prefix,
                                   char path[RVN_VFS_MAX_PATH + 1],
                                   char key[RVN_VFS_MAX_PATH + 1])
{
  size_t used = 0;
  if (len && separator((unsigned char)s[0]))
    return RVN_VFS_ERR_PATH;
  for (size_t i = 0; i < len;) {
    size_t start = i;
    while (i < len && !separator((unsigned char)s[i])) {
      unsigned char c = (unsigned char)s[i++];
      if (c < 0x20 || c == 0x7f || c == ':')
        return RVN_VFS_ERR_PATH;
    }
    size_t n = i - start;
    while (i < len && separator((unsigned char)s[i]))
      ++i;
    if (n == 1 && s[start] == '.')
      continue;
    if (n == 2 && s[start] == '.' && s[start + 1] == '.')
      return RVN_VFS_ERR_PATH;
    if (used == RVN_VFS_MAX_PATH || n > RVN_VFS_MAX_PATH - used - (used != 0))
      return RVN_VFS_ERR_PATH;
    if (used) {
      path[used] = key[used] = '/';
      ++used;
    }
    for (size_t j = 0; j < n; ++j, ++used) {
      path[used] = s[start + j];
      key[used] = (char)lower_ascii((unsigned char)s[start + j]);
    }
  }
  if (!used && !prefix)
    return RVN_VFS_ERR_PATH;
  path[used] = key[used] = '\0';
  return RVN_VFS_OK;
}

void rvn_vfs_init(struct rvn_vfs *vfs)
{
  if (vfs)
    *vfs = (struct rvn_vfs){0};
}

static void clear_entries(struct rvn_vfs_mount *mount)
{
  for (size_t i = 0; i < mount->count; ++i)
    free(mount->entries[i].key);
  free(mount->entries);
  mount->entries = NULL;
  mount->count = 0;
  mount->capacity = 0;
}

static void free_mount(struct rvn_vfs_mount *mount)
{
  clear_entries(mount);
  close(mount->fd);
  free(mount);
}

void rvn_vfs_destroy(struct rvn_vfs *vfs)
{
  if (!vfs)
    return;
  for (uint32_t i = 0; i < vfs->mount_count; ++i)
    free_mount(vfs->mounts[i]);
  rvn_vfs_init(vfs);
}

static enum rvn_vfs_err add_entry(struct rvn_vfs_mount *m, const char *path,
                                  const char *key, struct vfs_entry entry)
{
  if (m->count == RVN_VFS_MAX_ENTRIES_PER_MOUNT)
    return RVN_VFS_ERR_LIMIT;
  if (m->count == m->capacity) {
    size_t cap = m->capacity ? m->capacity * 2 : 32;
    struct vfs_entry *entries = realloc(m->entries, cap * sizeof *entries);
    if (!entries)
      return RVN_VFS_ERR_OOM;
    m->entries = entries;
    m->capacity = cap;
  }
  size_t len = strlen(key) + 1;
  entry.key = malloc(len * 2 + entry.raw_name_len);
  if (!entry.key)
    return RVN_VFS_ERR_OOM;
  memcpy(entry.key, key, len);
  memcpy(entry.key + len, path, len);
  entry.info.path = entry.key + len;
  if (entry.raw_name_len) {
    char *raw_name = entry.key + len * 2;
    memcpy(raw_name, entry.raw_name, entry.raw_name_len);
    entry.raw_name = raw_name;
  }
  m->entries[m->count++] = entry;
  return RVN_VFS_OK;
}

static int compare_entries(const void *a, const void *b)
{
  const struct vfs_entry *ea = a, *eb = b;
  return strcmp(ea->key, eb->key);
}

static enum rvn_vfs_err check_unique_entries(struct rvn_vfs_mount *m)
{
  if (m->count > 1)
    qsort(m->entries, m->count, sizeof *m->entries, compare_entries);
  for (size_t i = 1; i < m->count; ++i) {
    if (strcmp(m->entries[i - 1].key, m->entries[i].key) == 0)
      return RVN_VFS_ERR_AMBIGUOUS;
  }
  return RVN_VFS_OK;
}

static enum rvn_vfs_err finish_mount(struct rvn_vfs *vfs,
                                     struct rvn_vfs_mount *m,
                                     enum rvn_vfs_err err)
{
  if (err == RVN_VFS_OK)
    err = check_unique_entries(m);
  if (err == RVN_VFS_OK) {
    for (size_t i = 0; i < m->count; ++i)
      m->entries[i].info.mount_index = vfs->mount_count;
    vfs->mounts[vfs->mount_count++] = m;
  } else {
    free_mount(m);
  }
  return err;
}

static int invalid_mount_args(const struct rvn_vfs *vfs, const char *path)
{
  return !vfs || !path || !*path;
}

static uint16_t le16(const uint8_t *p)
{
  return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static uint32_t le32(const uint8_t *p)
{
  return (uint32_t)le16(p) | (uint32_t)le16(p + 2) << 16;
}

static uint64_t le64(const uint8_t *p)
{
  return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

/* Callers bound the entire interval by the file size obtained from fstat. */
static int read_at(int fd, uint64_t off, void *dst, size_t len)
{
  uint8_t *p = dst;
  while (len) {
    ssize_t n = pread(fd, p, len, (off_t)off);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return 0;
    p += n;
    off += (uint64_t)n;
    len -= (size_t)n;
  }
  return 1;
}

struct zip64_info {
  int has_eocd;
  uint64_t base;
  uint64_t z64_off;
  uint64_t total;
  uint64_t bytes;
  uint64_t cd_off;
};

#define ZIP64_SIG_CACHE 256u
#define ZIP64_SCAN_CHUNK 65536u
#define ZIP64_MAX_SCAN_BYTES (8u * 1024u * 1024u)

struct z64_sig_entry {
  uint64_t off;
  uint64_t end_off;
};

struct z64_scan_cache {
  int valid;
  int overflowed;
  uint64_t scanned_lo;
  uint64_t scanned_hi;
  uint64_t zip_size;
  uint64_t bytes_scanned;
  int prefix_cd_clear;
  uint64_t prefix_cd_span_start;
  uint64_t prefix_cd_span_end;
  uint64_t tail_cd_scanned;
  size_t count;
  uint8_t *buf;
  struct z64_sig_entry sigs[ZIP64_SIG_CACHE];
};

static int zip64_read(int fd, uint64_t off, uint8_t *buf, size_t size,
                      const uint8_t *tail, uint64_t tail_start, size_t tail_len)
{
  if (tail && off >= tail_start && size <= tail_len &&
      off - tail_start <= tail_len - size) {
    memcpy(buf, tail + (size_t)(off - tail_start), size);
    return 1;
  }
  return read_at(fd, off, buf, size);
}

static int zip64_scan_chunk(int fd, uint64_t pos, size_t step,
                            const uint8_t *tail, uint64_t tail_start, size_t tail_len,
                            struct z64_scan_cache *cache, uint32_t *probe_steps,
                            int record, uint64_t loc_off, uint64_t min_off, uint64_t max_off,
                            uint64_t *match)
{
  if (cache->bytes_scanned >= ZIP64_MAX_SCAN_BYTES || *probe_steps >= ZIP_MAX_PROBE_STEPS)
    return -2;
  if (step > ZIP64_MAX_SCAN_BYTES - cache->bytes_scanned)
    return -2;
  cache->bytes_scanned += step;
  ++*probe_steps;
  uint64_t avail = cache->zip_size - pos;
  size_t need = avail > step + 11u ? step + 11u : (size_t)avail;
  const uint8_t *p;
  if (tail && pos >= tail_start && need <= tail_len &&
      pos - tail_start <= tail_len - need) {
    p = tail + (size_t)(pos - tail_start);
  } else {
    if (!cache->buf) {
      cache->buf = malloc(ZIP64_SCAN_CHUNK + 12u);
      if (!cache->buf)
        return -3;
    }
    if (!read_at(fd, pos, cache->buf, need))
      return -1;
    p = cache->buf;
  }

  size_t search_len = need >= 12u ? (need - 11u < step ? need - 11u : step) : 0;
  const uint8_t *end = p + search_len;
  const uint8_t *cur = p;
  while (cur < end) {
    const uint8_t *hit = memchr(cur, 0x50, (size_t)(end - cur));
    if (!hit)
      break;
    cur = hit + 1;
    if (le32(hit) != 0x06064b50u)
      continue;
    uint64_t cand = pos + (uint64_t)(hit - p);
    uint64_t rem = le64(hit + 4);
    uint64_t remaining = cache->zip_size - cand;
    if (remaining < 12u + ZIP64_LOC_SIZE || rem < ZIP64_EOCD_MIN - 12u ||
        rem > remaining - 12u - ZIP64_LOC_SIZE)
      continue;
    uint64_t end_off = cand + 12u + rem;
    uint64_t eocd_off = end_off + ZIP64_LOC_SIZE;
    if (eocd_off < tail_start || cache->zip_size - eocd_off < ZIP_EOCD_SIZE)
      continue;
    uint8_t sig[4];
    if (!zip64_read(fd, end_off, sig, sizeof sig, tail, tail_start, tail_len))
      return -1;
    if (le32(sig) != 0x07064b50u)
      continue;
    if (record) {
      if (cache->count < ZIP64_SIG_CACHE)
        cache->sigs[cache->count++] = (struct z64_sig_entry){cand, end_off};
      else
        cache->overflowed = 1;
    }
    if (end_off == loc_off && cand >= min_off && cand < max_off &&
        (*match == UINT64_MAX || cand > *match))
      *match = cand;
  }
  return 0;
}

static int zip64_find_record(int fd, uint64_t loc_off, uint64_t lo, uint64_t hi,
                             const uint8_t *tail, uint64_t tail_start, size_t tail_len,
                             struct z64_scan_cache *cache, uint32_t *probe_steps,
                             uint64_t *match)
{
  if (!cache->valid) {
    cache->valid = 1;
    cache->scanned_lo = cache->scanned_hi = hi;
  }
  while (cache->scanned_hi < hi) {
    uint64_t remaining = hi - cache->scanned_hi;
    size_t step = remaining > ZIP64_SCAN_CHUNK ? ZIP64_SCAN_CHUNK : (size_t)remaining;
    int rc = zip64_scan_chunk(fd, cache->scanned_hi, step, tail, tail_start, tail_len,
                              cache, probe_steps, 1, loc_off, lo, hi, match);
    if (rc < 0)
      return rc;
    cache->scanned_hi += step;
  }

  for (size_t i = 0; i < cache->count; ++i) {
    const struct z64_sig_entry *sig = &cache->sigs[i];
    if (sig->end_off == loc_off && sig->off >= lo && sig->off < hi &&
        (*match == UINT64_MAX || sig->off > *match))
      *match = sig->off;
  }

  while (*match == UINT64_MAX && cache->scanned_lo > lo) {
    uint64_t remaining = cache->scanned_lo - lo;
    size_t step = remaining > ZIP64_SCAN_CHUNK ? ZIP64_SCAN_CHUNK : (size_t)remaining;
    uint64_t chunk_lo = cache->scanned_lo - step;
    int rc = zip64_scan_chunk(fd, chunk_lo, step, tail, tail_start, tail_len,
                              cache, probe_steps, 1, loc_off, lo, hi, match);
    if (rc < 0)
      return rc;
    cache->scanned_lo = chunk_lo;
  }

  if (cache->overflowed) {
    while (*match == UINT64_MAX && hi > lo) {
      uint64_t remaining = hi - lo;
      size_t step = remaining > ZIP64_SCAN_CHUNK ? ZIP64_SCAN_CHUNK : (size_t)remaining;
      hi -= step;
      int rc = zip64_scan_chunk(fd, hi, step, tail, tail_start, tail_len,
                                cache, probe_steps, 0, loc_off, lo, hi + step, match);
      if (rc < 0)
        return rc;
    }
  }
  return 0;
}

static int zip64_locator_valid(int fd, uint64_t eocd_off, int sentinel, int allow_scan,
                               const uint8_t *tail, uint64_t tail_start,
                               size_t tail_len, uint64_t hi_limit,
                               struct z64_scan_cache *cache, uint32_t *probe_steps,
                               struct zip64_info *out)
{
  if (out)
    *out = (struct zip64_info){0};
  if (eocd_off < ZIP64_LOC_SIZE)
    return 0;
  uint64_t loc_off = eocd_off - ZIP64_LOC_SIZE;
  uint8_t loc[ZIP64_LOC_SIZE];
  if (!zip64_read(fd, loc_off, loc, sizeof loc, tail, tail_start, tail_len))
    return -1;
  if (le32(loc) != 0x07064b50u)
    return 0;
  uint32_t loc_disk = le32(loc + 4);
  uint64_t z64_off = le64(loc + 8);
  uint32_t total_disks = le32(loc + 16);
  if (!total_disks || loc_disk >= total_disks)
    return 0;
  int multidisk = !hi_limit && sentinel && total_disks > 1;
  if (loc_off < ZIP64_EOCD_MIN || z64_off > loc_off - ZIP64_EOCD_MIN)
    return multidisk;
  if (!hi_limit)
    hi_limit = loc_off - ZIP64_EOCD_MIN + 1;
  if (z64_off >= hi_limit)
    return 0;

  uint8_t z64[ZIP64_EOCD_MIN];
  if (!zip64_read(fd, z64_off, z64, sizeof z64, tail, tail_start, tail_len))
    return -1;
  uint64_t base = 0;
  if (le32(z64) != 0x06064b50u || le64(z64 + 4) != loc_off - z64_off - 12u) {
    if (!allow_scan || z64_off == loc_off - ZIP64_EOCD_MIN)
      return multidisk;
    uint64_t match = UINT64_MAX;
    int rc = zip64_find_record(fd, loc_off, z64_off, hi_limit, tail, tail_start,
                               tail_len, cache, probe_steps, &match);
    if (rc < 0)
      return rc;
    if (match == UINT64_MAX)
      return multidisk;
    if (!zip64_read(fd, match, z64, sizeof z64, tail, tail_start, tail_len))
      return -1;
    base = match - z64_off;
    z64_off = match;
  }
  if (out) {
    *out = (struct zip64_info){
      .has_eocd = 1, .base = base, .z64_off = z64_off, .total = le64(z64 + 32),
      .bytes = le64(z64 + 40), .cd_off = le64(z64 + 48)
    };
  }
  return 1;
}

static enum rvn_vfs_err walk_zip_directory(struct rvn_vfs_mount *m,
                                           uint64_t cd_off, uint64_t end,
                                           uint64_t zip_base,
                                           uint16_t count,
                                           uint32_t *probe_steps,
                                           uint64_t *out_min_local_off);

static int zip_cd_dsig_match(int fd, uint64_t off, uint64_t end)
{
  uint8_t dsig[6];
  if (end < off || end - off < sizeof dsig)
    return 0;
  if (!read_at(fd, off, dsig, sizeof dsig))
    return -1;
  return le32(dsig) == 0x05054b50u &&
         6u + (uint64_t)le16(dsig + 4) == end - off;
}

static int read_equal_bytes(int fd, uint64_t off_a, uint64_t off_b, size_t len)
{
  uint8_t a[256], b[256];
  while (len) {
    size_t chunk = len < sizeof a ? len : sizeof a;
    if (!read_at(fd, off_a, a, chunk) || !read_at(fd, off_b, b, chunk))
      return -1;
    if (memcmp(a, b, chunk) != 0)
      return 0;
    off_a += chunk;
    off_b += chunk;
    len -= chunk;
  }
  return 1;
}

static int zip64_cd_extra(int fd, uint64_t extra_off, uint16_t extra_len,
                          uint32_t size32, uint32_t comp32, uint32_t local32,
                          uint64_t *size_out, uint64_t *comp_out, uint64_t *local_out,
                          uint32_t *probe_steps)
{
  uint8_t buf[512];
  uint64_t buf_base = extra_off;
  size_t buf_len = 0;
  while (extra_len >= 4) {
    if (*probe_steps >= ZIP_MAX_PROBE_STEPS)
      return -2;
    ++(*probe_steps);
    if (extra_off - buf_base + 4 > buf_len) {
      buf_base = extra_off;
      buf_len = extra_len < sizeof buf ? extra_len : sizeof buf;
      if (!read_at(fd, buf_base, buf, buf_len))
        return -1;
    }
    const uint8_t *header = buf + (size_t)(extra_off - buf_base);
    uint16_t len = le16(header + 2);
    extra_off += 4;
    extra_len -= 4;
    if (len > extra_len)
      return 0;
    if (le16(header) == 0x0001u) {
      uint8_t fallback[24];
      size_t pos = 0;
      size_t need = (size32 == UINT32_MAX ? 8u : 0u) +
                    (comp32 == UINT32_MAX ? 8u : 0u) +
                    (local32 == UINT32_MAX ? 8u : 0u);
      if (len < need)
        return 0;
      const uint8_t *values;
      if (extra_off - buf_base + need <= buf_len) {
        values = buf + (size_t)(extra_off - buf_base);
      } else {
        if (!read_at(fd, extra_off, fallback, need))
          return -1;
        values = fallback;
      }
      if (size32 == UINT32_MAX) {
        *size_out = le64(values + pos);
        pos += 8;
      }
      if (comp32 == UINT32_MAX) {
        *comp_out = le64(values + pos);
        pos += 8;
      }
      if (local32 == UINT32_MAX)
        *local_out = le64(values + pos);
      return 1;
    }
    extra_off += len;
    extra_len -= len;
  }
  return 0;
}

static int zip_triad_match(const uint8_t *p, uint32_t crc32, uint64_t comp,
                           uint64_t size)
{
  return le32(p) == crc32 && le32(p + 4) == comp && le32(p + 8) == size;
}

static int cd_first_entry_ok(int fd, uint64_t cd_off, uint64_t cd_end,
                             uint64_t zip_base)
{
  uint8_t cd[ZIP_CD_SIZE], lfh[ZIP_LOCAL_SIZE];
  if (cd_end < cd_off || cd_end - cd_off < sizeof cd || zip_base > cd_off)
    return 0;
  if (!read_at(fd, cd_off, cd, sizeof cd))
    return -1;
  uint16_t name_len = le16(cd + 28);
  unsigned fields = name_len + le16(cd + 30) + le16(cd + 32);
  uint32_t local32 = le32(cd + 42);
  uint64_t name_off = cd_off + sizeof cd;
  if (le32(cd) != 0x02014b50u || local32 == UINT32_MAX ||
      !name_len || name_len > RVN_VFS_MAX_PATH + 1 ||
      fields > cd_end - name_off || local32 > cd_off - zip_base)
    return 0;
  uint64_t local_off = zip_base + local32;
  if (cd_off - local_off < sizeof lfh + name_len)
    return 0;
  if (!read_at(fd, local_off, lfh, sizeof lfh))
    return -1;
  uint16_t flags = le16(cd + 8);
  if (le32(lfh) != 0x04034b50u || le16(lfh + 6) != flags ||
      le16(lfh + 8) != le16(cd + 10) || le16(lfh + 26) != name_len ||
      (!zip_triad_match(lfh + 14, le32(cd + 16), le32(cd + 20), le32(cd + 24)) &&
       !((flags & 8u) && zip_triad_match(lfh + 14, 0, 0, 0))))
    return 0;
  uint64_t local_name_off = local_off + sizeof lfh;
  uint64_t overhead = (uint64_t)name_len + le16(lfh + 28) + ((flags & 8u) ? 12u : 0u);
  if (overhead + le32(cd + 20) > cd_off - local_name_off)
    return 0;
  return read_equal_bytes(fd, name_off, local_name_off, name_len);
}

struct byte_range {
  uint64_t start, end;
};

static int compare_byte_ranges(const void *lhs, const void *rhs)
{
  const struct byte_range *a = lhs, *b = rhs;
  return (a->start > b->start) - (a->start < b->start);
}

static int push_byte_range(struct byte_range **ranges, struct byte_range **heap_ranges,
                            size_t *count, size_t *capacity, uint64_t start, uint64_t end)
{
  if (*count) {
    struct byte_range *last = &(*ranges)[*count - 1];
    if (start <= last->end && end >= last->start) {
      if (start < last->start)
        last->start = start;
      if (end > last->end)
        last->end = end;
      return 0;
    }
  }
  if (*count == *capacity) {
    if (*capacity > SIZE_MAX / sizeof **ranges / 2)
      return -3;
    size_t next_capacity = *capacity * 2;
    struct byte_range *next;
    if (*heap_ranges) {
      next = realloc(*heap_ranges, next_capacity * sizeof *next);
    } else {
      next = malloc(next_capacity * sizeof *next);
      if (next)
        memcpy(next, *ranges, *count * sizeof *next);
    }
    if (!next)
      return -3;
    *ranges = *heap_ranges = next;
    *capacity = next_capacity;
  }
  (*ranges)[(*count)++] = (struct byte_range){start, end};
  return 0;
}

static int cd_encloses_span(int fd, uint64_t cd_off, uint64_t cd_end,
                            uint64_t zip_base, uint64_t count, uint64_t span_start,
                            uint64_t span_end, int allow_corrupt_lfh,
                            const uint8_t *tail, uint64_t tail_start,
                            size_t tail_len, uint8_t *tail_state,
                            uint32_t *probe_steps, uint64_t *out_chain_end,
                            int *out_cd_blocked)
{
  struct byte_range stack_ranges[64];
  struct byte_range *ranges = stack_ranges;
  struct byte_range *heap_ranges = NULL;
  size_t rcount = 0, capacity = sizeof stack_ranges / sizeof *stack_ranges;
  int rc = 0;
  int cd_blocked = 0;
  if (out_chain_end)
    *out_chain_end = cd_off;
  if (out_cd_blocked)
    *out_cd_blocked = 0;
  uint64_t off = cd_off;
  uint64_t limit = allow_corrupt_lfh ? (cd_end - cd_off) / ZIP_CD_SIZE : count;
  for (uint64_t i = 0; i < limit; ++i) {
    int entry_cd_clamped = 0;
    int in_tail = tail_state && off >= tail_start && off - tail_start < tail_len;
    size_t rel = in_tail ? (size_t)(off - tail_start) : 0;
    if (cd_end - off < ZIP_CD_SIZE)
      break;
    if (in_tail && tail_state[rel] == 1 &&
        tail_len - rel >= ZIP_CD_SIZE &&
        le32(tail + rel) == 0x02014b50u) {
      const uint8_t *th = tail + rel;
      uint32_t tfields = (uint32_t)le16(th + 28) + le16(th + 30) + le16(th + 32);
      if (tfields > cd_end - (off + ZIP_CD_SIZE))
        goto done;
      uint64_t next_off = off + ZIP_CD_SIZE + tfields;
      if (off >= span_end || next_off <= span_start) {
        if (out_chain_end && *out_chain_end == off)
          *out_chain_end = next_off;
        off = next_off;
        continue;
      }
    }
    if (*probe_steps >= ZIP_MAX_PROBE_STEPS) {
      rc = -2;
      goto done;
    }
    ++*probe_steps;
    uint8_t h[ZIP_CD_SIZE];
    if (in_tail && tail_len - rel >= sizeof h)
      memcpy(h, tail + rel, sizeof h);
    else if (!read_at(fd, off, h, sizeof h)) {
      rc = -1;
      goto done;
    }
    if (allow_corrupt_lfh && le32(h) == 0x05054b50u) {
      int dsig = zip_cd_dsig_match(fd, off, cd_end);
      if (dsig < 0) {
        rc = -1;
        goto done;
      }
      if (dsig > 0)
        break;
    }
    int cd_sig_ok = le32(h) == 0x02014b50u;
    if (!cd_sig_ok && !allow_corrupt_lfh)
      goto done;
    uint64_t entry_off = off;
    uint16_t flags = le16(h + 8), method = le16(h + 10);
    uint32_t crc32 = le32(h + 16);
    uint32_t comp32 = le32(h + 20), size32 = le32(h + 24);
    uint16_t name_len = le16(h + 28), extra_len = le16(h + 30);
    uint32_t local32 = le32(h + 42);
    uint32_t fields = (uint32_t)name_len + extra_len + le16(h + 32);
    off += sizeof h;
    if (fields > cd_end - off)
      goto done;
    uint64_t name_off = off;
    off += fields;
    if (out_chain_end && cd_sig_ok && *out_chain_end == entry_off)
      *out_chain_end = off;
    uint64_t cd_extra_off = name_off + name_len;
    int cd_overlaps = entry_off < span_end && off > span_start;
    uint64_t size64 = size32;
    uint64_t comp = comp32, local_off = local32;
    int is_zip64 = (size32 == UINT32_MAX || comp32 == UINT32_MAX);
    if (is_zip64 || local32 == UINT32_MAX) {
      int decoded = zip64_cd_extra(fd, cd_extra_off, extra_len,
                                   size32, comp32, local32, &size64, &comp, &local_off,
                                   probe_steps);
      if (decoded < 0) {
        rc = decoded;
        goto done;
      }
      if (decoded == 0)
        continue;
    }
    if (local_off > cd_off - zip_base) {
      cd_blocked = 1;
      continue;
    }
    local_off += zip_base;
    if (!cd_overlaps && (local_off >= span_end || cd_off <= span_start)) {
      if (in_tail && local_off >= span_end)
        tail_state[rel] = 1;
      continue;
    }
    if (local_off >= cd_off || cd_off - local_off < (uint64_t)ZIP_LOCAL_SIZE + name_len) {
      cd_blocked = 1;
      continue;
    }
    uint64_t lfh_extra_off = local_off + ZIP_LOCAL_SIZE + name_len;
    uint8_t lfh[ZIP_LOCAL_SIZE];
    if (tail && local_off >= tail_start && tail_len >= sizeof lfh &&
        local_off - tail_start <= tail_len - sizeof lfh)
      memcpy(lfh, tail + (size_t)(local_off - tail_start), sizeof lfh);
    else if (!read_at(fd, local_off, lfh, sizeof lfh)) {
      rc = -1;
      goto done;
    }
    int len_ok = le16(lfh + 26) == name_len;
    if (!len_ok && !allow_corrupt_lfh)
      continue;
    uint64_t data_off = lfh_extra_off;
    uint16_t lfh_extra_len = le16(lfh + 28);
    uint32_t lfh_comp = le32(lfh + 18);
    uint64_t eff_comp = comp;
    if (lfh_extra_len <= cd_off - data_off) {
      data_off += lfh_extra_len;
    } else {
      entry_cd_clamped = 1;
      cd_blocked = 1;
      if (!allow_corrupt_lfh)
        continue;
    }
    if (allow_corrupt_lfh && eff_comp > cd_off - data_off) {
      entry_cd_clamped = 1;
      cd_blocked = 1;
      if (comp <= cd_off - lfh_extra_off) {
        data_off = lfh_extra_off;
      } else {
        eff_comp = lfh_comp;
        if (eff_comp > cd_off - data_off)
          data_off = lfh_extra_off;
      }
    }
    if (allow_corrupt_lfh && !is_zip64 && eff_comp < lfh_comp) {
      if (lfh_comp <= cd_off - data_off) {
        eff_comp = lfh_comp;
      } else {
        entry_cd_clamped = 1;
        cd_blocked = 1;
      }
    }
    if (eff_comp > cd_off - data_off) {
      entry_cd_clamped = 1;
      cd_blocked = 1;
      continue;
    }
    uint64_t dd_off = data_off + eff_comp;
    uint64_t dd_avail = cd_off - dd_off;
    uint64_t dd_len = 0;
    int has_dd = (flags & 8u) || (allow_corrupt_lfh && (le16(lfh + 6) & 8u));
    if (has_dd) {
      size_t min_dd = is_zip64 ? 20u : 12u;
      size_t want = is_zip64 ? 24u : 16u;
      if (dd_avail < want) {
        entry_cd_clamped = 1;
        cd_blocked = 1;
      }
      if (dd_avail >= min_dd) {
        uint8_t dd[24];
        size_t rlen = dd_avail >= want ? want : (size_t)dd_avail;
        if (!read_at(fd, dd_off, dd, rlen)) {
          rc = -1;
          goto done;
        }
        int signed_dd = rlen == want && le32(dd) == 0x08074b50u;
        if (!is_zip64) {
          if (signed_dd && zip_triad_match(dd + 4, crc32, comp32, size32))
            dd_len = 16;
          else if (zip_triad_match(dd, crc32, comp32, size32))
            dd_len = 12;
        } else {
          if (signed_dd && le32(dd + 4) == crc32 &&
              le64(dd + 8) == comp && le64(dd + 16) == size64)
            dd_len = 24;
          else if (le32(dd) == crc32 && le64(dd + 4) == comp && le64(dd + 12) == size64)
            dd_len = 20;
        }
        if (!dd_len && allow_corrupt_lfh)
          dd_len = signed_dd ? want : min_dd;
      }
    }
    uint64_t local_end = dd_off + dd_len;
    int local_overlaps = local_off < span_end && local_end > span_start;
    if (!cd_overlaps && !local_overlaps) {
      if (in_tail && !entry_cd_clamped)
        tail_state[rel] = 1;
      continue;
    }
    int sig_ok = le32(lfh) == 0x04034b50u;
    int meta_ok = le16(lfh + 6) == flags && le16(lfh + 8) == method &&
                  (zip_triad_match(lfh + 14, crc32, comp32, size32) ||
                   ((flags & 8u) && zip_triad_match(lfh + 14, 0, 0, 0)));
    int matched = cd_sig_ok && allow_corrupt_lfh && sig_ok && meta_ok;
    if (!matched && len_ok && (sig_ok || (cd_sig_ok && allow_corrupt_lfh && meta_ok)) &&
        (cd_sig_ok || meta_ok) && (name_len || !allow_corrupt_lfh)) {
      int eq = read_equal_bytes(fd, name_off, local_off + ZIP_LOCAL_SIZE, name_len);
      if (eq < 0) {
        rc = -1;
        goto done;
      }
      matched = eq > 0;
    }
    if (matched) {
      if ((local_off < span_start && span_end <= local_end) ||
          (entry_off <= span_start && span_end <= off)) {
        rc = 1;
        goto done;
      }
      if (local_overlaps) {
        uint64_t rs = local_off < span_start ? span_start :
                      (local_off == span_start ? span_start + 1 : local_off);
        uint64_t re = local_end > span_end ? span_end : local_end;
        if (rs < re) {
          rc = push_byte_range(&ranges, &heap_ranges, &rcount, &capacity, rs, re);
          if (rc < 0)
            goto done;
        }
      }
      if (cd_overlaps) {
        uint64_t rs = entry_off < span_start ? span_start : entry_off;
        uint64_t re = off > span_end ? span_end : off;
        if (rs < re) {
          rc = push_byte_range(&ranges, &heap_ranges, &rcount, &capacity, rs, re);
          if (rc < 0)
            goto done;
        }
      }
    } else if (in_tail && !cd_overlaps) {
      tail_state[rel] = 1;
    }
  }
  if (off < cd_end && off < span_end && cd_end > span_start) {
    int dsig = zip_cd_dsig_match(fd, off, cd_end);
    if (dsig < 0) {
      rc = -1;
      goto done;
    }
    if (dsig > 0) {
      if (off + 6u <= span_start && span_end <= cd_end) {
        rc = 1;
        goto done;
      }
      if (span_start < off) {
        uint64_t re = cd_end > span_end ? span_end : cd_end;
        rc = push_byte_range(&ranges, &heap_ranges, &rcount, &capacity, off, re);
        if (rc < 0)
          goto done;
      }
    }
  }
  if (rcount > 0) {
    qsort(ranges, rcount, sizeof *ranges, compare_byte_ranges);
    uint64_t cov = span_start;
    for (size_t k = 0; k < rcount; ++k) {
      if (ranges[k].start <= cov && ranges[k].end > cov)
        cov = ranges[k].end;
    }
    rc = cov >= span_end ? 1 : 0;
  }

done:
  if (out_cd_blocked)
    *out_cd_blocked = cd_blocked;
  free(heap_ranges);
  return rc;
}

static enum rvn_vfs_err cd_probe_err(int rc)
{
  if (rc == -1)
    return RVN_VFS_ERR_IO;
  if (rc == -3)
    return RVN_VFS_ERR_OOM;
  return RVN_VFS_ERR_LIMIT;
}

static int probe_encloses(int fd, uint64_t cd_off, uint64_t cd_end,
                          uint64_t zip_base, uint64_t span_start, uint64_t span_end,
                          const uint8_t *tail, uint64_t tail_start, size_t tail_len,
                          uint8_t *tail_state, uint64_t tail_state_base,
                          uint8_t *tail_state_zero, uint32_t *probe_steps)
{
  int enclosed = 0;
  if (cd_off < span_end || zip_base < span_start)
    enclosed = cd_encloses_span(fd, cd_off, cd_end, zip_base, 0,
                                span_start, span_end, 1, tail, tail_start, tail_len,
                                zip_base == tail_state_base ? tail_state :
                                (zip_base == 0 ? tail_state_zero : NULL),
                                probe_steps, NULL, NULL);
  if (enclosed == 0 && zip_base > 0 && (cd_off < span_end || span_start > 0))
    enclosed = cd_encloses_span(fd, cd_off, cd_end, 0, 0,
                                span_start, span_end, 1, tail, tail_start, tail_len,
                                tail_state_base == 0 ? tail_state : tail_state_zero,
                                probe_steps, NULL, NULL);
  return enclosed;
}

static int locate_classic_cd(uint64_t eocd_off, uint32_t bytes, uint32_t off,
                             uint64_t *cd_off_out, uint64_t *zip_base_out,
                             int *bad_bounds_out)
{
  *zip_base_out = 0;
  *bad_bounds_out = 1;
  if (bytes <= eocd_off) {
    *cd_off_out = eocd_off - bytes;
    if ((uint64_t)off <= *cd_off_out) {
      *zip_base_out = *cd_off_out - off;
      *bad_bounds_out = 0;
    }
    return 1;
  }
  if (eocd_off >= ZIP_CD_SIZE && (uint64_t)off <= eocd_off - ZIP_CD_SIZE) {
    *cd_off_out = off;
    return 1;
  }
  *cd_off_out = 0;
  return 0;
}

static int probe_classic_encloses(int fd, uint64_t cd_off, uint64_t cd_end,
                                  uint64_t zip_base, uint32_t off,
                                  uint64_t span_start, uint64_t span_end,
                                  const uint8_t *tail, uint64_t tail_start, size_t tail_len,
                                  uint8_t *tail_state, uint64_t tail_state_base,
                                  uint8_t *tail_state_zero, uint32_t *probe_steps,
                                  int *used_alt_off)
{
  if (used_alt_off)
    *used_alt_off = 0;
  int enclosed = 0;
  if (cd_end >= cd_off && cd_end - cd_off >= ZIP_CD_SIZE) {
    enclosed = probe_encloses(fd, cd_off, cd_end, zip_base, span_start, span_end,
                               tail, tail_start, tail_len, tail_state, tail_state_base,
                               tail_state_zero, probe_steps);
    if (enclosed != 0)
      return enclosed;
  }
  if ((uint64_t)off != cd_off) {
    if ((uint64_t)off + 6u <= span_start && span_end <= cd_end) {
      int dsig = zip_cd_dsig_match(fd, (uint64_t)off, cd_end);
      if (dsig != 0) {
        if (dsig > 0 && used_alt_off)
          *used_alt_off = 1;
        return dsig;
      }
    }
    if (cd_end >= ZIP_CD_SIZE && (uint64_t)off <= cd_end - ZIP_CD_SIZE) {
      enclosed = probe_encloses(fd, (uint64_t)off, cd_end, 0, span_start, span_end,
                                 tail, tail_start, tail_len, tail_state, tail_state_base,
                                 tail_state_zero, probe_steps);
      if (enclosed > 0 && used_alt_off)
        *used_alt_off = 1;
    }
  }
  return enclosed;
}

static int probe_unsupported_encloses(int fd, uint64_t eocd_off,
                                     uint32_t bytes, uint32_t off, int zip64,
                                     const struct zip64_info *z64,
                                     uint64_t span_start, uint64_t span_end,
                                     const uint8_t *tail, uint64_t start, size_t len,
                                     uint8_t *tail_state, uint64_t tail_state_base,
                                     uint8_t *tail_state_zero,
                                     struct z64_scan_cache *z64_cache, uint32_t *probe_steps)
{
  if (z64->has_eocd) {
    struct zip64_info cur = *z64;
    for (;;) {
      int in_z64_ext = cur.z64_off + ZIP64_EOCD_MIN <= span_start &&
                       span_end <= eocd_off - ZIP64_LOC_SIZE;
      if (in_z64_ext)
        return 1;

      uint64_t c_bytes = (bytes == UINT32_MAX || cur.bytes) ? cur.bytes : bytes;
      uint64_t raw_off = (off == UINT32_MAX || cur.cd_off) ? cur.cd_off : off;
      uint64_t c_end = cur.z64_off;
      uint64_t c_off = 0;
      int can_check = 0;
      if (c_bytes >= ZIP_CD_SIZE && c_bytes <= c_end) {
        c_off = c_end - c_bytes;
        can_check = 1;
      }
      if (can_check) {
        uint64_t c_base = raw_off <= c_off ? c_off - raw_off : cur.base;
        int enclosed = probe_encloses(fd, c_off, c_end, c_base, span_start, span_end,
                                       tail, start, len, tail_state, tail_state_base,
                                       tail_state_zero, probe_steps);
        if (!enclosed && cur.base > 0 && cur.base != c_base)
          enclosed = probe_encloses(fd, c_off, c_end, cur.base, span_start, span_end,
                                     tail, start, len, tail_state, tail_state_base,
                                     tail_state_zero, probe_steps);
        if (enclosed)
          return enclosed;
      }
      if (c_end >= ZIP_CD_SIZE && raw_off <= c_end - ZIP_CD_SIZE) {
        if (!can_check || raw_off != c_off) {
          int enclosed = probe_encloses(fd, raw_off, c_end, 0, span_start, span_end,
                                         tail, start, len, tail_state, tail_state_base,
                                         tail_state_zero, probe_steps);
          if (enclosed != 0)
            return enclosed;
        }
        if (cur.base > 0 && cur.base <= c_end - ZIP_CD_SIZE &&
            raw_off <= c_end - ZIP_CD_SIZE - cur.base && cur.base + raw_off != c_off) {
          int enclosed = probe_encloses(fd, cur.base + raw_off, c_end, cur.base,
                                         span_start, span_end, tail, start, len, tail_state,
                                         tail_state_base, tail_state_zero, probe_steps);
          if (enclosed != 0)
            return enclosed;
        }
      }
      if (!cur.base || !cur.z64_off)
        break;
      int loc_ok = zip64_locator_valid(fd, eocd_off, 1, 1, tail, start, len, cur.z64_off,
                                       z64_cache, probe_steps, &cur);
      if (loc_ok < 0)
        return loc_ok;
      if (!loc_ok)
        break;
    }
    return 0;
  }

  uint64_t c_off = 0, c_end = 0, c_base = 0;
  int can_check = 0;
  int enclosed = 0;
  if (!zip64) {
    int bad_bounds;
    int have_cd = locate_classic_cd(eocd_off, bytes, off, &c_off, &c_base, &bad_bounds);
    c_end = eocd_off;
    if (bytes <= eocd_off && bytes >= 6 &&
        c_off + 6u <= span_start && span_end <= c_end) {
      int dsig = zip_cd_dsig_match(fd, c_off, c_end);
      if (dsig != 0)
        return dsig;
    }
    if (have_cd)
      return probe_classic_encloses(fd, c_off, c_end, c_base, off, span_start, span_end,
                                     tail, start, len, tail_state, tail_state_base,
                                     tail_state_zero, probe_steps, NULL);
    if ((uint64_t)off + 6u <= span_start && span_end <= eocd_off)
      return zip_cd_dsig_match(fd, (uint64_t)off, eocd_off);
    return 0;
  } else {
    if (bytes != UINT32_MAX && bytes >= ZIP_CD_SIZE && bytes <= eocd_off) {
      c_off = eocd_off - bytes;
      c_end = eocd_off;
      c_base = (off != UINT32_MAX && (uint64_t)off <= c_off) ? c_off - off : 0;
      can_check = 1;
    } else if ((bytes == UINT32_MAX || bytes < ZIP_CD_SIZE) && off != UINT32_MAX &&
               eocd_off >= ZIP_CD_SIZE && (uint64_t)off <= eocd_off - ZIP_CD_SIZE) {
      c_off = off;
      c_end = eocd_off;
      can_check = 1;
    } else if (bytes == UINT32_MAX && off == UINT32_MAX) {
      if (z64_cache->prefix_cd_span_start != span_start ||
          z64_cache->prefix_cd_span_end != span_end) {
        z64_cache->prefix_cd_clear = 0;
        z64_cache->tail_cd_scanned = start;
        z64_cache->prefix_cd_span_start = span_start;
        z64_cache->prefix_cd_span_end = span_end;
      }
      uint64_t tail_hi = (eocd_off >= ZIP_CD_SIZE && eocd_off - ZIP_CD_SIZE >= start)
                         ? eocd_off - ZIP_CD_SIZE + 1 : start;
      uint64_t scan_lo = z64_cache->tail_cd_scanned >= start ? z64_cache->tail_cd_scanned : start;
      if (tail_hi > scan_lo) {
        uint64_t slice = tail_hi - scan_lo;
        uint32_t cost = 1u + (uint32_t)(slice / 64u);
        if (cost > ZIP_MAX_PROBE_STEPS - *probe_steps)
          return -2;
        *probe_steps += cost;
        const uint8_t *cur = tail + (size_t)(scan_lo - start);
        const uint8_t *end = tail + (size_t)(tail_hi - start);
        uint64_t skip_until = 0, first_recheck = 0;
        int recheck = 0;
        uint8_t *state = tail_state_base == 0 ? tail_state : tail_state_zero;
        while (cur < end) {
          const uint8_t *hit = memchr(cur, 0x50, (size_t)(end - cur));
          if (!hit)
            break;
          cur = hit + 1;
          uint64_t cand = start + (uint64_t)(hit - tail);
          uint32_t sig = le32(hit);
          if (sig == 0x05054b50u && cand + 6u <= span_start && span_end <= eocd_off) {
            if (!recheck)
              first_recheck = cand;
            recheck = 1;
            int dsig = zip_cd_dsig_match(fd, cand, eocd_off);
            if (dsig != 0)
              return dsig;
          }
          if (sig == 0x02014b50u && cand >= skip_until) {
            uint64_t chain_end;
            int cd_blocked;
            int probe = cd_encloses_span(fd, cand, z64_cache->zip_size, 0, 0,
                                         span_start, span_end, 1, tail, start, len,
                                         state, probe_steps, &chain_end, &cd_blocked);
            if (probe < 0)
              return probe;
            if (probe > 0) {
              probe = cd_encloses_span(fd, cand, eocd_off, 0, 0,
                                       span_start, span_end, 1, tail, start, len,
                                       state, probe_steps, NULL, NULL);
              if (probe != 0)
                return probe;
              if (!recheck)
                first_recheck = cand;
              recheck = 1;
            } else if (!cd_blocked && chain_end > cand) {
              skip_until = chain_end;
            }
          }
        }
        z64_cache->tail_cd_scanned = recheck ? first_recheck : tail_hi;
      }
      if (!enclosed && start > 0 && !z64_cache->prefix_cd_clear) {
        uint64_t scan_end = start < eocd_off ? start : eocd_off;
        uint64_t skip_until = 0;
        int saw_dsig = 0, saw_tail_clipped = 0;
        uint8_t *state = tail_state_base == 0 ? tail_state : tail_state_zero;
        if (!z64_cache->buf) {
          z64_cache->buf = malloc(ZIP64_SCAN_CHUNK + 12u);
          if (!z64_cache->buf)
            return -3;
        }
        for (uint64_t pos = 0; pos < scan_end;) {
          if (z64_cache->bytes_scanned >= ZIP64_MAX_SCAN_BYTES ||
              *probe_steps >= ZIP_MAX_PROBE_STEPS)
            return -2;
          uint64_t remaining = scan_end - pos;
          uint64_t budget = ZIP64_MAX_SCAN_BYTES - z64_cache->bytes_scanned;
          if (remaining > budget)
            remaining = budget;
          size_t step = remaining > ZIP64_SCAN_CHUNK ? ZIP64_SCAN_CHUNK : (size_t)remaining;
          z64_cache->bytes_scanned += step;
          ++*probe_steps;
          uint64_t avail = z64_cache->zip_size - pos;
          size_t need = avail > step + 3u ? step + 3u : (size_t)avail;
          uint8_t *p = z64_cache->buf;
          if (!read_at(fd, pos, p, need))
            return -1;
          size_t search_len = need >= 4u ? (need - 3u < step ? need - 3u : step) : 0;
          const uint8_t *end = p + search_len;
          const uint8_t *cur = p;
          while (cur < end) {
            const uint8_t *hit = memchr(cur, 0x50, (size_t)(end - cur));
            if (!hit)
              break;
            cur = hit + 1;
            uint64_t cand = pos + (uint64_t)(hit - p);
            uint32_t sig = le32(hit);
            if (sig == 0x05054b50u && cand + 6u <= span_start && span_end <= eocd_off) {
              saw_dsig = 1;
              int dsig = zip_cd_dsig_match(fd, cand, eocd_off);
              if (dsig != 0)
                return dsig;
            }
            if (sig == 0x02014b50u && cand >= skip_until &&
                eocd_off >= ZIP_CD_SIZE && cand <= eocd_off - ZIP_CD_SIZE) {
              uint64_t chain_end;
              int cd_blocked;
              int probe = cd_encloses_span(fd, cand, z64_cache->zip_size, 0, 0,
                                           span_start, span_end, 1, tail, start, len,
                                           state, probe_steps, &chain_end, &cd_blocked);
              if (probe < 0)
                return probe;
              if (probe > 0) {
                probe = cd_encloses_span(fd, cand, eocd_off, 0, 0,
                                         span_start, span_end, 1, tail, start, len,
                                         state, probe_steps, NULL, NULL);
                if (probe != 0)
                  return probe;
                saw_tail_clipped = 1;
              } else if (!cd_blocked && chain_end > cand) {
                skip_until = chain_end;
              }
            }
          }
          pos += step;
        }
        if (!saw_dsig && !saw_tail_clipped)
          z64_cache->prefix_cd_clear = 1;
      }
    }
  }
  if (!enclosed && can_check)
    enclosed = probe_encloses(fd, c_off, c_end, c_base,
                               span_start, span_end,
                               tail, start, len, tail_state, tail_state_base,
                               tail_state_zero, probe_steps);
  if (!enclosed && bytes != UINT32_MAX && bytes >= ZIP_CD_SIZE && bytes <= eocd_off &&
      off != UINT32_MAX && eocd_off >= ZIP_CD_SIZE &&
      (uint64_t)off <= eocd_off - ZIP_CD_SIZE && (uint64_t)off != c_off)
    enclosed = probe_encloses(fd, (uint64_t)off, eocd_off, 0, span_start, span_end,
                               tail, start, len, tail_state, tail_state_base,
                               tail_state_zero, probe_steps);
  return enclosed;
}

static int classic_eocd_has_valid_dir(struct rvn_vfs_mount *m, uint64_t eocd_off,
                                      uint16_t disk, uint16_t cd_disk,
                                      uint16_t disk_count, uint16_t total,
                                      uint32_t bytes, uint32_t off,
                                      uint32_t *probe_steps)
{
  if (disk || cd_disk || disk_count != total)
    return 0;
  uint64_t cd_off, zip_base;
  int bad_bounds;
  int have_cd = locate_classic_cd(eocd_off, bytes, off, &cd_off, &zip_base, &bad_bounds);
  if (!have_cd || bad_bounds)
    return 0;
  if (!total)
    return bytes >= 6 ? zip_cd_dsig_match(m->fd, cd_off, eocd_off) : 0;
  if ((uint64_t)total * ZIP_CD_SIZE > eocd_off - cd_off)
    return 0;
  int first_ok = cd_first_entry_ok(m->fd, cd_off, eocd_off, zip_base);
  if (first_ok <= 0)
    return first_ok < 0 ? -1 : 0;

  uint64_t pos = cd_off;
  for (unsigned i = 0; i < total; ++i) {
    if (*probe_steps >= ZIP_MAX_PROBE_STEPS)
      return -2;
    ++*probe_steps;
    if (eocd_off - pos < ZIP_CD_SIZE)
      return 0;
    uint8_t h[ZIP_CD_SIZE];
    if (!read_at(m->fd, pos, h, sizeof h))
      return -1;
    if (le32(h) != 0x02014b50u || le16(h + 34) ||
        le32(h + 20) == UINT32_MAX || le32(h + 24) == UINT32_MAX ||
        le32(h + 42) == UINT32_MAX)
      return 0;
    uint32_t fields = (uint32_t)le16(h + 28) + le16(h + 30) + le16(h + 32);
    pos += sizeof h;
    if (fields > eocd_off - pos)
      return 0;
    pos += fields;
  }
  if (pos == eocd_off)
    return 1;
  return zip_cd_dsig_match(m->fd, pos, eocd_off);
}

static int zip64_cd_verified(int fd, uint32_t bytes, uint32_t off,
                             const struct zip64_info *z64, uint32_t *probe_steps)
{
  if (!z64->has_eocd)
    return 0;
  uint64_t c_bytes = (bytes == UINT32_MAX || z64->bytes) ? z64->bytes : bytes;
  uint64_t raw_off = (off == UINT32_MAX || z64->cd_off) ? z64->cd_off : off;
  uint64_t c_end = z64->z64_off;
  if (c_bytes > c_end)
    return 0;
  uint64_t c_off = c_end - c_bytes;
  if (c_bytes >= 6 && c_bytes < ZIP_CD_SIZE)
    return zip_cd_dsig_match(fd, c_off, c_end);
  if (c_bytes < ZIP_CD_SIZE)
    return 0;

  uint8_t h[ZIP_CD_SIZE];
  if (!read_at(fd, c_off, h, sizeof h))
    return -1;
  if (le32(h) == 0x05054b50u)
    return zip_cd_dsig_match(fd, c_off, c_end);
  if (le32(h) != 0x02014b50u)
    return 0;
  uint16_t name_len = le16(h + 28), extra_len = le16(h + 30);
  uint32_t fields = (uint32_t)name_len + extra_len + le16(h + 32);
  if (!name_len || fields > c_end - (c_off + ZIP_CD_SIZE))
    return 0;

  uint64_t size64 = le32(h + 24), comp = le32(h + 20), local_off = le32(h + 42);
  if (size64 == UINT32_MAX || comp == UINT32_MAX || local_off == UINT32_MAX) {
    int decoded = zip64_cd_extra(fd, c_off + ZIP_CD_SIZE + name_len, extra_len,
                                 le32(h + 24), le32(h + 20), le32(h + 42),
                                 &size64, &comp, &local_off, probe_steps);
    if (decoded <= 0)
      return decoded;
  }

  uint64_t bases[] = {raw_off <= c_off ? c_off - raw_off : z64->base, z64->base, 0};
  for (unsigned i = 0; i < sizeof bases / sizeof bases[0]; ++i) {
    uint64_t b = bases[i];
    if ((i > 0 && b == bases[0]) || (i > 1 && b == bases[1]))
      continue;
    if (b > c_off || local_off > c_off - b ||
        c_off - (b + local_off) < (uint64_t)ZIP_LOCAL_SIZE + name_len)
      continue;
    uint8_t lfh[ZIP_LOCAL_SIZE];
    if (!read_at(fd, b + local_off, lfh, sizeof lfh))
      return -1;
    if (le32(lfh) == 0x04034b50u && le16(lfh + 26) == name_len) {
      int equal = read_equal_bytes(fd, c_off + ZIP_CD_SIZE,
                                   b + local_off + ZIP_LOCAL_SIZE, name_len);
      if (equal != 0)
        return equal;
    }
  }
  return 0;
}

static int zip64_probe_eocd(struct rvn_vfs_mount *m, uint64_t eocd_off, int sentinel,
                            uint16_t disk, uint16_t cd_disk, uint16_t disk_count,
                            uint16_t total, uint32_t bytes, uint32_t off,
                            const uint8_t *tail, uint64_t tail_start, size_t tail_len,
                            struct z64_scan_cache *cache, uint32_t *probe_steps,
                            struct zip64_info *out)
{
  if (out)
    *out = (struct zip64_info){0};
  if (sentinel)
    return zip64_locator_valid(m->fd, eocd_off, 1, 1, tail, tail_start, tail_len,
                               0, cache, probe_steps, out);

  if (eocd_off < ZIP64_LOC_SIZE)
    return 0;
  uint8_t sig[4];
  if (!zip64_read(m->fd, eocd_off - ZIP64_LOC_SIZE, sig, sizeof sig,
                   tail, tail_start, tail_len))
    return -1;
  if (le32(sig) != 0x07064b50u)
    return 0;
  int classic_ok = classic_eocd_has_valid_dir(m, eocd_off, disk, cd_disk, disk_count,
                                              total, bytes, off, probe_steps);
  if (classic_ok < 0)
    return classic_ok;
  if (classic_ok > 0)
    return 0;
  return zip64_locator_valid(m->fd, eocd_off, 0, 1, tail, tail_start, tail_len,
                             0, cache, probe_steps, out);
}

static int unsupported_cd_verified(int fd, uint64_t eocd_off, uint16_t total,
                                   uint32_t bytes, uint32_t off, int zip64,
                                   int has_zip64_loc, int bad_bounds, int bad_total,
                                   int allow_bad_total, uint64_t cd_off, uint64_t cd_len)
{
  if (!zip64) {
    if (bad_bounds || cd_len < ZIP_CD_SIZE || (!allow_bad_total && bad_total))
      return 0;
  } else {
    if (has_zip64_loc)
      return 0;
    if (bytes != UINT32_MAX && !total && bytes >= 6 && bytes <= eocd_off)
      return zip_cd_dsig_match(fd, eocd_off - bytes, eocd_off);
    if (bytes != UINT32_MAX && bytes >= ZIP_CD_SIZE && bytes <= eocd_off &&
        (allow_bad_total || !bad_total)) {
      cd_off = eocd_off - bytes;
    } else if (bytes == UINT32_MAX && off != UINT32_MAX &&
               eocd_off >= ZIP_CD_SIZE && (uint64_t)off <= eocd_off - ZIP_CD_SIZE &&
               (allow_bad_total || (total && (uint64_t)total * ZIP_CD_SIZE <= eocd_off - off))) {
      cd_off = off;
    } else {
      return 0;
    }
  }
  uint8_t sig[4];
  if (!read_at(fd, cd_off, sig, sizeof sig))
    return -1;
  return le32(sig) == 0x02014b50u;
}

/* keep_best is 0 for backward recovery, 1 for a kept archive, or 2 for a kept empty archive. */
static enum rvn_vfs_err try_tail_outer_eocd(struct rvn_vfs_mount *m,
                                           const uint8_t *tail, uint64_t start,
                                           size_t len, size_t stop_i,
                                           uint64_t span_start, uint64_t span_end,
                                           int keep_best, uint8_t *tail_state,
                                           uint64_t tail_state_base, uint8_t *tail_state_zero,
                                           struct z64_scan_cache *z64_cache,
                                           uint32_t *check_steps)
{
  unsigned checked = 0;
  int unchecked = 0;
  int found = 0;
  int found_empty = 0;
  size_t best_k = 0;
  uint64_t best_min_local = 0, best_cd_end = 0, best_zip_base = 0;
  /* Scan from len - ZIP_EOCD_SIZE down to stop_i to test outermost archives first. */
  for (size_t k = len - ZIP_EOCD_SIZE + 1; k > stop_i;) {
    if (*check_steps >= ZIP_MAX_PROBE_STEPS) {
      unchecked = 1;
      break;
    }
    if (!keep_best && checked >= 64) {
      if (found)
        unchecked = 1;
      break;
    }
    --k;
    const uint8_t *e = tail + k;
    if (le32(e) != 0x06054b50u || le16(e + 20) != len - k - ZIP_EOCD_SIZE)
      continue;
    uint16_t disk = le16(e + 4), cd_disk = le16(e + 6);
    uint16_t disk_count = le16(e + 8), total = le16(e + 10);
    uint32_t bytes = le32(e + 12), off = le32(e + 16);
    uint64_t cd_end = start + k;
    if (cd_end < span_end)
      continue;
    uint64_t cd_off, zip_base;
    int bad_bounds;
    int have_cd = locate_classic_cd(cd_end, bytes, off, &cd_off, &zip_base, &bad_bounds);
    uint64_t cd_len = have_cd ? cd_end - cd_off : 0;
    int bad_total = !have_cd || !total || (uint64_t)total * ZIP_CD_SIZE > cd_len;
    int zip64 = bytes == UINT32_MAX || off == UINT32_MAX;
    if (!keep_best && found && cd_end + ZIP_EOCD_SIZE > best_min_local)
      continue;
    if (keep_best) {
      int sentinel = disk == UINT16_MAX || cd_disk == UINT16_MAX ||
                     disk_count == UINT16_MAX || total == UINT16_MAX || zip64;
      struct zip64_info z64;
      int loc_ok = zip64_probe_eocd(m, cd_end, sentinel, disk, cd_disk, disk_count,
                                    total, bytes, off, tail, start, len, z64_cache,
                                    check_steps, &z64);
      if (loc_ok < 0)
        return cd_probe_err(loc_ok);
      zip64 = zip64 || loc_ok > 0;
      if (!zip64 && !have_cd)
        continue;
      int has_probe_cd = cd_len >= ZIP_CD_SIZE ||
                         (!zip64 && cd_end >= ZIP_CD_SIZE && (uint64_t)off <= cd_end - ZIP_CD_SIZE);
      int probe_bad_total = !disk && !cd_disk && has_probe_cd && bad_total;
      int multidisk = disk || cd_disk || (disk_count != total && !probe_bad_total);
      if (zip64 || multidisk) {
        int enclosed = probe_unsupported_encloses(m->fd, cd_end, bytes, off, zip64,
                                                   &z64, span_start, span_end,
                                                   tail, start, len, tail_state,
                                                   tail_state_base, tail_state_zero,
                                                   z64_cache, check_steps);
        if (enclosed < 0)
          return cd_probe_err(enclosed);
        if (enclosed > 0) {
          clear_entries(m);
          return RVN_VFS_ERR_UNSUPPORTED;
        }
        if (keep_best == 2) {
          int ver;
          if (loc_ok > 0)
            ver = zip64_cd_verified(m->fd, bytes, off, &z64, check_steps);
          else
            ver = unsupported_cd_verified(m->fd, cd_end, total, bytes, off, zip64,
                                          0, bad_bounds, bad_total, 0, cd_off, cd_len);
          if (ver < 0)
            return cd_probe_err(ver);
          if (ver > 0) {
            clear_entries(m);
            return RVN_VFS_ERR_FORMAT;
          }
        }
        continue;
      }
    } else if ((!found || found_empty) && !disk && !cd_disk && disk_count == total &&
               !total && !zip64 && !bad_bounds && have_cd) {
      if (span_end && (!bytes || cd_off + 6u > span_start || span_end > cd_end))
        continue;
      if (bytes) {
        if (bytes < 6)
          continue;
        int dsig = zip_cd_dsig_match(m->fd, cd_off, cd_end);
        if (dsig < 0) {
          clear_entries(m);
          return RVN_VFS_ERR_IO;
        }
        if (!dsig)
          continue;
      }
      if (*check_steps >= ZIP_MAX_PROBE_STEPS) {
        unchecked = 1;
        break;
      }
      ++(*check_steps);
      int loc_ok = zip64_probe_eocd(m, cd_end, 0, disk, cd_disk, disk_count, total,
                                   bytes, off, tail, start, len, z64_cache, check_steps, NULL);
      if (loc_ok == -2) {
        unchecked = 1;
        break;
      }
      if (loc_ok < 0) {
        clear_entries(m);
        return cd_probe_err(loc_ok);
      }
      if (loc_ok > 0)
        continue;
      clear_entries(m);
      m->cd_off = cd_off;
      found = 1;
      found_empty = 1;
      best_k = k;
      best_min_local = cd_off;
      best_cd_end = cd_end;
      best_zip_base = zip_base;
      if (best_min_local == 0)
        break;
      continue;
    } else if (found) {
      int has_loc_sig = 0;
      if (!zip64 && cd_end >= ZIP64_LOC_SIZE) {
        uint8_t sig[4];
        if (!zip64_read(m->fd, cd_end - ZIP64_LOC_SIZE, sig, sizeof sig,
                        tail, start, len)) {
          clear_entries(m);
          return RVN_VFS_ERR_IO;
        }
        has_loc_sig = le32(sig) == 0x07064b50u;
      }
      if (zip64 || has_loc_sig || disk || cd_disk || disk_count != total) {
        int sentinel = disk == UINT16_MAX || cd_disk == UINT16_MAX ||
                       disk_count == UINT16_MAX || total == UINT16_MAX || zip64;
        if (sentinel || has_loc_sig) {
          struct zip64_info z64;
          int loc_ok = zip64_probe_eocd(m, cd_end, sentinel, disk, cd_disk, disk_count,
                                        total, bytes, off, tail, start, len, z64_cache,
                                        check_steps, &z64);
          if (loc_ok < 0) {
            clear_entries(m);
            return cd_probe_err(loc_ok);
          }
          if (loc_ok > 0) {
            int zv = zip64_cd_verified(m->fd, bytes, off, &z64, check_steps);
            if (zv < 0) {
              clear_entries(m);
              return cd_probe_err(zv);
            }
            if (zv > 0) {
              clear_entries(m);
              return RVN_VFS_ERR_UNSUPPORTED;
            }
          }
        }
        continue;
      }
      if (!total && !bad_bounds && have_cd) {
        if (!bytes) {
          clear_entries(m);
          return RVN_VFS_ERR_FORMAT;
        }
        if (bytes >= 6) {
          int dsig = zip_cd_dsig_match(m->fd, cd_off, cd_end);
          if (dsig < 0) {
            clear_entries(m);
            return RVN_VFS_ERR_IO;
          }
          if (dsig > 0) {
            clear_entries(m);
            return RVN_VFS_ERR_FORMAT;
          }
        }
        continue;
      }
      if (bad_total || bad_bounds || !have_cd)
        continue;
    } else if (disk || cd_disk || disk_count != total || bad_total || zip64 ||
               bad_bounds || !have_cd) {
      continue;
    }
    if (keep_best) {
      int malformed_dsig = 0;
      if (bytes <= cd_end && cd_len >= 6 && cd_off + 6u <= span_start) {
        int dsig = zip_cd_dsig_match(m->fd, cd_off, cd_end);
        if (dsig < 0)
          return cd_probe_err(dsig);
        if (dsig > 0) {
          clear_entries(m);
          if (bad_bounds || total)
            return RVN_VFS_ERR_FORMAT;
          m->cd_off = cd_off;
          if (k < len - ZIP_EOCD_SIZE) {
            memset(tail_state, 0, len * 2);
            enum rvn_vfs_err err = try_tail_outer_eocd(m, tail, start, len, k + 1,
                                                       cd_off, cd_end + ZIP_EOCD_SIZE,
                                                       2, tail_state, zip_base,
                                                       tail_state_zero, z64_cache,
                                                       check_steps);
            if (err != RVN_VFS_OK)
              clear_entries(m);
            return err;
          }
          return RVN_VFS_OK;
        }
        if (!total && cd_len >= ZIP_CD_SIZE) {
          uint8_t sig[4];
          if (!read_at(m->fd, cd_off, sig, sizeof sig))
            return RVN_VFS_ERR_IO;
          malformed_dsig = le32(sig) == 0x05054b50u;
        }
      }
      int used_alt_off;
      int enclosed = probe_classic_encloses(m->fd, cd_off, cd_end, zip_base, off,
                                             span_start, span_end, tail, start, len, tail_state,
                                             tail_state_base, tail_state_zero, check_steps,
                                             &used_alt_off);
      if (enclosed < 0)
        return cd_probe_err(enclosed);
      if (bad_bounds || bad_total || used_alt_off) {
        if (enclosed > 0 || malformed_dsig) {
          clear_entries(m);
          return RVN_VFS_ERR_FORMAT;
        }
        continue;
      }
      if (!enclosed) {
        if (keep_best == 2) {
          if (*check_steps >= ZIP_MAX_PROBE_STEPS) {
            unchecked = 1;
            break;
          }
          ++(*check_steps);
          int first_ok = cd_first_entry_ok(m->fd, cd_off, cd_end, zip_base);
          if (first_ok < 0) {
            clear_entries(m);
            return RVN_VFS_ERR_IO;
          }
          if (first_ok > 0) {
            struct rvn_vfs_mount trial = {.fd = m->fd, .zip_size = m->zip_size};
            uint64_t min_local_off;
            enum rvn_vfs_err candidate = walk_zip_directory(&trial, cd_off, cd_end, zip_base,
                                                           total, check_steps, &min_local_off);
            clear_entries(&trial);
            if (candidate == RVN_VFS_OK) {
              clear_entries(m);
              return RVN_VFS_ERR_FORMAT;
            }
            if (candidate == RVN_VFS_ERR_LIMIT) {
              unchecked = 1;
              break;
            }
            if (candidate == RVN_VFS_ERR_IO || candidate == RVN_VFS_ERR_OOM) {
              clear_entries(m);
              return candidate;
            }
          }
        }
        continue;
      }
    }
    if (!keep_best) {
      if (*check_steps >= ZIP_MAX_PROBE_STEPS) {
        unchecked = 1;
        break;
      }
      ++(*check_steps);
      int first_ok = cd_first_entry_ok(m->fd, cd_off, cd_end, zip_base);
      if (first_ok < 0) {
        clear_entries(m);
        return RVN_VFS_ERR_IO;
      }
      if (!first_ok)
        continue;
      int loc_ok = zip64_probe_eocd(m, cd_end, total == UINT16_MAX, disk, cd_disk,
                                   disk_count, total, bytes, off, tail, start, len,
                                   z64_cache, check_steps, NULL);
      if (loc_ok == -2) {
        unchecked = 1;
        break;
      }
      if (loc_ok < 0) {
        clear_entries(m);
        return cd_probe_err(loc_ok);
      }
      if (loc_ok != 0)
        continue;
      ++checked;
    }
    struct rvn_vfs_mount trial = {.fd = m->fd, .zip_size = m->zip_size};
    uint64_t min_local_off;
    enum rvn_vfs_err candidate = walk_zip_directory(&trial, cd_off, cd_end, zip_base,
                                                     total, check_steps, &min_local_off);
    if (candidate == RVN_VFS_OK && span_end) {
      int enclosed = cd_encloses_span(m->fd, cd_off, cd_end, zip_base, total,
                                      span_start, span_end, 0, NULL, 0, 0, NULL,
                                      check_steps, NULL, NULL);
      if (enclosed == -2) {
        clear_entries(&trial);
        unchecked = 1;
        break;
      }
      if (enclosed < 0) {
        clear_entries(&trial);
        clear_entries(m);
        return cd_probe_err(enclosed);
      }
      if (!enclosed)
        candidate = RVN_VFS_ERR_FORMAT;
    }
    if (candidate == RVN_VFS_OK) {
      clear_entries(m);
      m->entries = trial.entries;
      m->count = trial.count;
      m->capacity = trial.capacity;
      m->cd_off = cd_off;
      if (!keep_best) {
        found = 1;
        found_empty = 0;
        best_k = k;
        best_min_local = min_local_off;
        best_cd_end = cd_end;
        best_zip_base = zip_base;
        if (best_min_local == 0)
          break;
        continue;
      }
      /* Higher-offset EOCDs were already checked against [span_start, span_end).
         Lower offsets cannot enclose cd_end + ZIP_EOCD_SIZE. */
      span_start = min_local_off;
      span_end = cd_end + ZIP_EOCD_SIZE;
      keep_best = 1;
      break;
    }
    clear_entries(&trial);
    if (candidate == RVN_VFS_ERR_LIMIT) {
      unchecked = 1;
      break;
    }
    if (keep_best) {
      clear_entries(m);
      return candidate;
    }
    if (candidate == RVN_VFS_ERR_IO || candidate == RVN_VFS_ERR_OOM) {
      clear_entries(m);
      return candidate;
    }
  }
  if (!keep_best && found && !unchecked) {
    if (best_k < len - ZIP_EOCD_SIZE && (best_min_local > 0 || found_empty)) {
      memset(tail_state, 0, len * 2);
      enum rvn_vfs_err err = try_tail_outer_eocd(m, tail, start, len, best_k + 1,
                                                 best_min_local, best_cd_end + ZIP_EOCD_SIZE,
                                                 found_empty ? 2 : 1, tail_state, best_zip_base,
                                                 tail_state_zero, z64_cache, check_steps);
      if (err != RVN_VFS_OK)
        clear_entries(m);
      return err;
    }
    return RVN_VFS_OK;
  }
  if (keep_best && !unchecked)
    return RVN_VFS_OK;
  clear_entries(m);
  return RVN_VFS_ERR_LIMIT;
}

static enum rvn_vfs_err zip_directory(struct rvn_vfs_mount *m)
{
  struct z64_scan_cache z64_cache = {.zip_size = m->zip_size};
  enum rvn_vfs_err err = RVN_VFS_ERR_FORMAT;
  uint8_t *tail = NULL;
  if (m->zip_size < ZIP_EOCD_SIZE)
    goto done;
  size_t len = UINT16_MAX + ZIP_EOCD_SIZE;
  if (m->zip_size < len)
    len = (size_t)m->zip_size;
  tail = malloc(len * 3);
  if (!tail) {
    err = RVN_VFS_ERR_OOM;
    goto done;
  }
  uint8_t *tail_state = tail + len;
  uint8_t *tail_state_zero = tail + len * 2;
  memset(tail_state, 0, len * 2);
  uint64_t start = m->zip_size - len;
  if (!read_at(m->fd, start, tail, len)) {
    err = RVN_VFS_ERR_IO;
    goto done;
  }
  int have_best = 0;
  uint64_t best_min_local_off = 0;
  uint64_t best_eocd_off = 0;
  int polyglot_after_empty = 0;
  uint64_t polyglot_end = 0;
  int have_empty = 0;
  uint64_t empty_eocd_off = 0;
  uint64_t empty_cd_off = 0;
  uint64_t tail_state_base = 0;
  int have_verified_err = 0;
  uint64_t verified_err_eocd_off = 0;
  enum rvn_vfs_err verified_err = RVN_VFS_ERR_FORMAT;
  int have_candidate_err = 0;
  enum rvn_vfs_err candidate_err = RVN_VFS_ERR_FORMAT;
  int spec_limit = 0;
  uint32_t spec_steps = 0;
  uint32_t probe_steps = 0;
  unsigned rejected_count = 0, rejected_next = 0;
  struct cd_probe {
    uint64_t off, end, base;
    uint16_t total;
  } rejected[ZIP_REJECTED_CACHE];
  size_t i;
  for (i = 0; i <= len - ZIP_EOCD_SIZE; ++i) {
    uint32_t *steps = have_best ? &probe_steps : &spec_steps;
    if (*steps >= ZIP_MAX_PROBE_STEPS)
      goto recover_outer;
    const uint8_t *e = tail + i;
    if (le32(e) != 0x06054b50u || le16(e + 20) != len - i - ZIP_EOCD_SIZE)
      continue;
    uint16_t disk = le16(e + 4), cd_disk = le16(e + 6);
    uint16_t disk_count = le16(e + 8), total = le16(e + 10);
    uint32_t bytes = le32(e + 12), off = le32(e + 16);
    uint64_t eocd_off = start + i;
    int sentinel = disk == UINT16_MAX || cd_disk == UINT16_MAX ||
                   disk_count == UINT16_MAX || total == UINT16_MAX ||
                   bytes == UINT32_MAX || off == UINT32_MAX;
    struct zip64_info z64 = {0};
    int loc_ok = zip64_probe_eocd(m, eocd_off, sentinel, disk, cd_disk, disk_count,
                                  total, bytes, off, tail, start, len, &z64_cache,
                                  steps, &z64);
    if (loc_ok == -2) {
      if (have_best)
        goto recover_outer;
      spec_limit = 1;
      continue;
    }
    if (loc_ok < 0) {
      clear_entries(m);
      err = cd_probe_err(loc_ok);
      goto done;
    }
    int has_zip64_loc = loc_ok > 0;
    int zip64 = has_zip64_loc || bytes == UINT32_MAX || off == UINT32_MAX;
    uint64_t cd_off = 0, cd_end = eocd_off, zip_base = 0;
    int have_cd = 0, bad_bounds = 0;
    if (!zip64)
      have_cd = locate_classic_cd(eocd_off, bytes, off, &cd_off, &zip_base, &bad_bounds);
    if (!zip64 && (!have_cd || (bad_bounds && !have_best)))
      continue;
    uint64_t cd_len = (zip64 || !have_cd) ? (uint64_t)bytes : cd_end - cd_off;
    int bad_total = !total || (uint64_t)total * ZIP_CD_SIZE > cd_len;
    int has_probe_cd = cd_len >= ZIP_CD_SIZE ||
                       (!zip64 && cd_end >= ZIP_CD_SIZE && (uint64_t)off <= cd_end - ZIP_CD_SIZE);
    int probe_bad_total = have_best && !disk && !cd_disk && has_probe_cd && bad_total;
    int multidisk = disk || cd_disk || (disk_count != total && !probe_bad_total);
    if (zip64 || multidisk) {
      int verified = unsupported_cd_verified(m->fd, eocd_off, total, bytes, off, zip64,
                                             has_zip64_loc, bad_bounds, bad_total,
                                             have_best, cd_off, cd_len);
      if (verified < 0) {
        clear_entries(m);
        err = RVN_VFS_ERR_IO;
        goto done;
      }
      if (have_best && eocd_off >= best_eocd_off + ZIP_EOCD_SIZE) {
        int enclosed = probe_unsupported_encloses(m->fd, eocd_off, bytes, off, zip64, &z64,
                                                   best_min_local_off,
                                                   best_eocd_off + ZIP_EOCD_SIZE,
                                                   tail, start, len, tail_state,
                                                   tail_state_base, tail_state_zero,
                                                   &z64_cache, &probe_steps);
        if (enclosed == -2)
          goto recover_outer;
        if (enclosed < 0) {
          clear_entries(m);
          err = cd_probe_err(enclosed);
          goto done;
        }
        if (enclosed > 0) {
          clear_entries(m);
          have_best = 0;
          have_verified_err = 1;
          verified_err_eocd_off = eocd_off;
          verified_err = RVN_VFS_ERR_UNSUPPORTED;
        }
      } else if (have_empty && eocd_off >= empty_eocd_off + ZIP_EOCD_SIZE) {
        int enclosed = probe_unsupported_encloses(m->fd, eocd_off, bytes, off, zip64, &z64,
                                                   empty_cd_off,
                                                   empty_eocd_off + ZIP_EOCD_SIZE,
                                                   tail, start, len, tail_state,
                                                   tail_state_base, tail_state_zero,
                                                   &z64_cache, steps);
        if (enclosed == -2)
          goto recover_outer;
        if (enclosed < 0) {
          clear_entries(m);
          err = cd_probe_err(enclosed);
          goto done;
        }
        if (enclosed > 0) {
          have_empty = 0;
          polyglot_after_empty = 0;
          polyglot_end = 0;
          have_verified_err = 1;
          verified_err_eocd_off = eocd_off;
          verified_err = RVN_VFS_ERR_UNSUPPORTED;
        }
      }
      int zv = 0;
      if (has_zip64_loc && !have_best && !have_verified_err) {
        zv = zip64_cd_verified(m->fd, bytes, off, &z64, steps);
        if (zv == -2) {
          spec_limit = 1;
          continue;
        }
        if (zv < 0) {
          clear_entries(m);
          err = cd_probe_err(zv);
          goto done;
        }
      }
      if (have_empty) {
        if (zv > 0 || verified > 0) {
          polyglot_after_empty = 1;
          polyglot_end = eocd_off + ZIP_EOCD_SIZE;
        }
      } else if (zv > 0) {
        have_verified_err = 1;
        verified_err_eocd_off = eocd_off;
        verified_err = RVN_VFS_ERR_UNSUPPORTED;
      } else if (verified > 0 && !have_best && !have_verified_err && !have_candidate_err) {
        have_candidate_err = 1;
        candidate_err = RVN_VFS_ERR_UNSUPPORTED;
      }
      if (err == RVN_VFS_ERR_FORMAT)
        err = RVN_VFS_ERR_UNSUPPORTED;
      continue;
    }
    if (have_best && eocd_off < best_eocd_off + ZIP_EOCD_SIZE)
      continue;
    if (bad_bounds) {
      uint64_t span_end = best_eocd_off + ZIP_EOCD_SIZE;
      int enclosed = 0;
      if (bytes <= cd_end && cd_len >= 6 && cd_off + 6u <= best_min_local_off)
        enclosed = zip_cd_dsig_match(m->fd, cd_off, cd_end);
      if (!enclosed)
        enclosed = probe_classic_encloses(m->fd, cd_off, cd_end, zip_base, off,
                                          best_min_local_off, span_end,
                                          tail, start, len, tail_state, tail_state_base,
                                          tail_state_zero, &probe_steps, NULL);
      if (enclosed == -2)
        goto recover_outer;
      if (enclosed < 0) {
        clear_entries(m);
        err = cd_probe_err(enclosed);
        goto done;
      }
      if (enclosed > 0) {
        clear_entries(m);
        have_best = 0;
        have_verified_err = 1;
        verified_err_eocd_off = eocd_off;
        verified_err = RVN_VFS_ERR_FORMAT;
      }
      continue;
    }
    if (!total) {
      uint8_t sig[4] = {0};
      int dsig = 0;
      if (bytes >= sizeof sig) {
        if (!read_at(m->fd, cd_off, sig, sizeof sig)) {
          clear_entries(m);
          err = RVN_VFS_ERR_IO;
          goto done;
        }
        dsig = le32(sig) == 0x05054b50u && bytes >= 6;
        if (dsig) {
          uint8_t dsig_len[2];
          if (!read_at(m->fd, cd_off + sizeof sig, dsig_len, sizeof dsig_len)) {
            clear_entries(m);
            err = RVN_VFS_ERR_IO;
            goto done;
          }
          if (6u + le16(dsig_len) == bytes) {
            if (have_best) {
              if (cd_off + 6u <= best_min_local_off && best_eocd_off + ZIP_EOCD_SIZE <= cd_end) {
                clear_entries(m);
                have_best = 0;
                have_empty = 1;
                polyglot_after_empty = 0;
                empty_eocd_off = eocd_off;
                empty_cd_off = cd_off;
              }
            } else if (have_empty) {
              uint64_t req_end = polyglot_after_empty ? polyglot_end : empty_eocd_off + ZIP_EOCD_SIZE;
              if (cd_off + 6u <= empty_cd_off && req_end <= cd_end) {
                empty_eocd_off = eocd_off;
                empty_cd_off = cd_off;
                polyglot_after_empty = 0;
                polyglot_end = 0;
              }
            } else if (have_verified_err) {
              if (cd_off + 6u <= verified_err_eocd_off &&
                  verified_err_eocd_off + ZIP_EOCD_SIZE <= cd_end) {
                have_verified_err = 0;
                have_empty = 1;
                polyglot_after_empty = 0;
                empty_eocd_off = eocd_off;
                empty_cd_off = cd_off;
              }
            } else if (!have_candidate_err) {
              have_empty = 1;
              empty_eocd_off = eocd_off;
              empty_cd_off = cd_off;
            }
            continue;
          }
        }
      }
      if (have_best) {
        int probe = probe_classic_encloses(m->fd, cd_off, cd_end, zip_base, off,
                                           best_min_local_off, best_eocd_off + ZIP_EOCD_SIZE,
                                           tail, start, len, tail_state, tail_state_base,
                                           tail_state_zero, &probe_steps, NULL);
        if (probe == -2)
          goto recover_outer;
        if (probe < 0) {
          clear_entries(m);
          err = cd_probe_err(probe);
          goto done;
        }
        /* A bad signature length can still leave the child inside the CD. */
        if (probe > 0 || (dsig && cd_off + 6u <= best_min_local_off &&
                          best_eocd_off + ZIP_EOCD_SIZE <= cd_end)) {
          clear_entries(m);
          have_best = 0;
          have_verified_err = 1;
          verified_err_eocd_off = eocd_off;
          verified_err = RVN_VFS_ERR_FORMAT;
        }
      } else if (!bytes) {
        if (!have_empty && !have_verified_err && !have_candidate_err) {
          have_empty = 1;
          empty_eocd_off = eocd_off;
          empty_cd_off = cd_off;
        }
      } else if (bytes >= sizeof sig && le32(sig) == 0x02014b50u &&
                 !have_verified_err && !have_empty && !have_candidate_err) {
        have_candidate_err = 1;
        candidate_err = RVN_VFS_ERR_FORMAT;
      }
      continue;
    }
    if (bad_total) {
      if (have_best) {
        int probe = probe_classic_encloses(m->fd, cd_off, cd_end, zip_base, off,
                                           best_min_local_off, best_eocd_off + ZIP_EOCD_SIZE,
                                           tail, start, len, tail_state, tail_state_base,
                                           tail_state_zero, &probe_steps, NULL);
        if (probe == -2)
          goto recover_outer;
        if (probe < 0) {
          clear_entries(m);
          err = cd_probe_err(probe);
          goto done;
        }
        if (probe > 0) {
          clear_entries(m);
          have_best = 0;
          have_verified_err = 1;
          verified_err_eocd_off = eocd_off;
          verified_err = RVN_VFS_ERR_FORMAT;
        }
      } else if (bytes >= ZIP_CD_SIZE && !have_verified_err && !have_empty && !have_candidate_err) {
        uint8_t sig[4];
        if (!read_at(m->fd, cd_off, sig, sizeof sig)) {
          clear_entries(m);
          err = RVN_VFS_ERR_IO;
          goto done;
        }
        if (le32(sig) == 0x02014b50u) {
          have_candidate_err = 1;
          candidate_err = RVN_VFS_ERR_FORMAT;
        }
      }
      continue;
    }
    uint8_t sig[4];
    if (!read_at(m->fd, cd_off, sig, sizeof sig)) {
      clear_entries(m);
      err = RVN_VFS_ERR_IO;
      goto done;
    }
    if (le32(sig) != 0x02014b50u) {
      if (have_best) {
        int probe = probe_classic_encloses(m->fd, cd_off, cd_end, zip_base, off,
                                           best_min_local_off, best_eocd_off + ZIP_EOCD_SIZE,
                                           tail, start, len, tail_state, tail_state_base,
                                           tail_state_zero, &probe_steps, NULL);
        if (probe == -2)
          goto recover_outer;
        if (probe < 0) {
          clear_entries(m);
          err = cd_probe_err(probe);
          goto done;
        }
        if (probe > 0) {
          clear_entries(m);
          have_best = 0;
          have_verified_err = 1;
          verified_err_eocd_off = eocd_off;
          verified_err = RVN_VFS_ERR_FORMAT;
        }
      } else if (!have_verified_err && !have_empty && !have_candidate_err) {
        have_candidate_err = 1;
        candidate_err = RVN_VFS_ERR_FORMAT;
      }
      continue;
    }
    unsigned j = 0;
    for (; j < rejected_count; ++j) {
      if (rejected[j].off == cd_off && rejected[j].end == cd_end &&
          rejected[j].base == zip_base && rejected[j].total == total)
        break;
    }
    if (j < rejected_count)
      continue;
    if (have_best) {
      int used_alt_off;
      int pre_enclosed = probe_classic_encloses(m->fd, cd_off, cd_end, zip_base, off,
                                                 best_min_local_off, best_eocd_off + ZIP_EOCD_SIZE,
                                                 tail, start, len, tail_state, tail_state_base,
                                                 tail_state_zero, &probe_steps, &used_alt_off);
      if (pre_enclosed == -2)
        goto recover_outer;
      if (pre_enclosed < 0) {
        clear_entries(m);
        err = cd_probe_err(pre_enclosed);
        goto done;
      }
      if (pre_enclosed > 0 && used_alt_off) {
        clear_entries(m);
        have_best = 0;
        have_verified_err = 1;
        verified_err_eocd_off = eocd_off;
        verified_err = RVN_VFS_ERR_FORMAT;
        continue;
      }
      if (pre_enclosed == 0)
        continue;
    }
    uint64_t min_local_off = 0;
    struct rvn_vfs_mount trial = {.fd = m->fd, .zip_size = m->zip_size};
    enum rvn_vfs_err candidate = walk_zip_directory(&trial, cd_off, cd_end, zip_base, total,
                                                    steps, &min_local_off);
    if (candidate == RVN_VFS_OK) {
      int accept = 0;
      uint32_t enclose_steps = 0;
      if (have_best) {
        int enclosed = cd_encloses_span(m->fd, cd_off, cd_end, zip_base, total,
                                        best_min_local_off,
                                        best_eocd_off + ZIP_EOCD_SIZE,
                                        0, NULL, 0, 0, NULL, &enclose_steps, NULL, NULL);
        if (enclosed < 0) {
          clear_entries(&trial);
          clear_entries(m);
          err = cd_probe_err(enclosed);
          goto done;
        }
        if (enclosed > 0)
          accept = 1;
      } else if (have_empty) {
        uint64_t req_end = polyglot_after_empty ? polyglot_end : empty_eocd_off + ZIP_EOCD_SIZE;
        int enclosed = cd_encloses_span(m->fd, cd_off, cd_end, zip_base, total, empty_cd_off,
                                        req_end,
                                        0, NULL, 0, 0, NULL, &enclose_steps, NULL, NULL);
        if (enclosed < 0) {
          clear_entries(&trial);
          err = cd_probe_err(enclosed);
          goto done;
        }
        if (enclosed > 0) {
          accept = 1;
          have_empty = 0;
          polyglot_after_empty = 0;
          polyglot_end = 0;
        } else {
          polyglot_after_empty = 1;
          polyglot_end = eocd_off + ZIP_EOCD_SIZE;
        }
      } else if (have_verified_err) {
        int enclosed = cd_encloses_span(m->fd, cd_off, cd_end, zip_base, total,
                                        verified_err_eocd_off,
                                        verified_err_eocd_off + ZIP_EOCD_SIZE,
                                        0, NULL, 0, 0, NULL, &enclose_steps, NULL, NULL);
        if (enclosed < 0) {
          clear_entries(&trial);
          err = cd_probe_err(enclosed);
          goto done;
        }
        if (enclosed > 0) {
          accept = 1;
          have_verified_err = 0;
        }
      } else {
        accept = 1;
      }
      if (accept) {
        clear_entries(m);
        m->entries = trial.entries;
        m->count = trial.count;
        m->capacity = trial.capacity;
        m->cd_off = cd_off;
        have_best = 1;
        best_min_local_off = min_local_off;
        best_eocd_off = eocd_off;
        memset(tail_state, 0, len * 2);
        tail_state_base = zip_base;
        if (best_min_local_off == 0)
          break;
      } else {
        clear_entries(&trial);
      }
      continue;
    }
    clear_entries(&trial);
    if (candidate == RVN_VFS_ERR_OOM || candidate == RVN_VFS_ERR_IO) {
      clear_entries(m);
      err = candidate;
      goto done;
    }
    if (candidate == RVN_VFS_ERR_LIMIT)
      goto recover_outer;
    rejected[rejected_next++ % ZIP_REJECTED_CACHE] =
      (struct cd_probe){cd_off, cd_end, zip_base, total};
    if (rejected_count < ZIP_REJECTED_CACHE)
      ++rejected_count;
    if (have_best) {
      clear_entries(m);
      have_best = 0;
      have_verified_err = 1;
      verified_err_eocd_off = eocd_off;
      verified_err = candidate;
    } else if (!have_verified_err && !have_empty && !have_candidate_err) {
      have_candidate_err = 1;
      candidate_err = candidate;
    }
    if (err == RVN_VFS_ERR_FORMAT || candidate == RVN_VFS_ERR_UNSUPPORTED)
      err = candidate;
    continue;
  }
  if (!have_best && (spec_limit || spec_steps >= ZIP_MAX_PROBE_STEPS)) {
    i = 0;
    goto recover_outer;
  }
  if (have_best) {
    err = RVN_VFS_OK;
  } else if (have_empty) {
    err = polyglot_after_empty ? RVN_VFS_ERR_FORMAT : RVN_VFS_OK;
    if (!polyglot_after_empty)
      m->cd_off = empty_cd_off;
  } else if (have_verified_err) {
    err = verified_err;
  } else if (have_candidate_err) {
    err = candidate_err;
  }
  goto done;

recover_outer: {
    uint64_t span_start = 0, span_end = 0;
    uint32_t recovery_steps = 0;
    int keep_mode = have_best ? 1 : 0;
    if (have_best) {
      span_start = best_min_local_off;
      span_end = best_eocd_off + ZIP_EOCD_SIZE;
    } else if (have_empty) {
      span_start = empty_cd_off;
      span_end = polyglot_after_empty ? polyglot_end : empty_eocd_off + ZIP_EOCD_SIZE;
      if (!polyglot_after_empty) {
        m->cd_off = empty_cd_off;
        keep_mode = 2;
      }
    } else if (have_verified_err) {
      span_start = verified_err_eocd_off;
      span_end = verified_err_eocd_off + ZIP_EOCD_SIZE;
    }
    err = try_tail_outer_eocd(m, tail, start, len, i, span_start, span_end, keep_mode,
                             tail_state, tail_state_base, tail_state_zero, &z64_cache,
                             &recovery_steps);
    if (err != RVN_VFS_OK)
      clear_entries(m);
  }

done:
  free(z64_cache.buf);
  free(tail);
  return err;
}

static int compare_spans(const void *lhs, const void *rhs)
{
  const struct zip_span *a = lhs, *b = rhs;
  return (a->local_off > b->local_off) - (a->local_off < b->local_off);
}

static enum rvn_vfs_err read_zip_directory(struct rvn_vfs_mount *m,
                                          uint64_t cd_off, uint64_t end, uint64_t zip_base,
                                          uint16_t count, struct zip_span *spans,
                                          uint32_t *probe_steps)
{
  uint64_t off = cd_off;
  for (unsigned i = 0; i < count; ++i) {
    if (*probe_steps >= ZIP_MAX_PROBE_STEPS)
      return RVN_VFS_ERR_LIMIT;
    ++*probe_steps;
    uint64_t cd_entry_off = off;
    uint8_t h[ZIP_CD_SIZE];
    if (end - off < sizeof h)
      return RVN_VFS_ERR_FORMAT;
    if (!read_at(m->fd, off, h, sizeof h))
      return RVN_VFS_ERR_IO;
    if (le32(h) != 0x02014b50u)
      return RVN_VFS_ERR_FORMAT;
    unsigned name_len = le16(h + 28);
    unsigned fields = name_len + le16(h + 30) + le16(h + 32);
    uint32_t comp = le32(h + 20), size = le32(h + 24);
    uint32_t local32 = le32(h + 42);
    struct vfs_entry entry = {
      .info = {.size = size, .is_zip = 1},
      .crc32 = le32(h + 16),
      .method = le16(h + 10), .flags = le16(h + 8)
    };
    off += sizeof h;
    if (fields > end - off)
      return RVN_VFS_ERR_FORMAT;
    if (le16(h + 34) || comp == UINT32_MAX || size == UINT32_MAX ||
        local32 == UINT32_MAX)
      return RVN_VFS_ERR_UNSUPPORTED;
    if ((uint64_t)local32 > cd_off - zip_base)
      return RVN_VFS_ERR_FORMAT;
    entry.local_off = zip_base + local32;
    uint64_t overhead = (uint64_t)ZIP_LOCAL_SIZE + name_len + ((entry.flags & 8u) ? 12u : 0u);
    if (overhead > cd_off - entry.local_off || comp > cd_off - entry.local_off - overhead)
      return RVN_VFS_ERR_FORMAT;
    uint64_t min_end = entry.local_off + overhead + comp;
    if (!name_len || name_len > RVN_VFS_MAX_PATH + 1)
      return RVN_VFS_ERR_PATH;
    char name[RVN_VFS_MAX_PATH + 1];
    char path[RVN_VFS_MAX_PATH + 1], key[RVN_VFS_MAX_PATH + 1];
    if (!read_at(m->fd, off, name, name_len))
      return RVN_VFS_ERR_IO;
    off += fields;
    enum rvn_vfs_err err = normalize(name, name_len, 0, path, key);
    if (err != RVN_VFS_OK)
      return err;
    if (entry.method == 0 && ((entry.flags & 1u) ? comp < size : comp != size))
      return RVN_VFS_ERR_FORMAT;
    int is_dir = separator((unsigned char)name[name_len - 1]);
    if (is_dir && size != 0)
      return RVN_VFS_ERR_FORMAT;
    if (!is_dir && name_len > RVN_VFS_MAX_PATH)
      return RVN_VFS_ERR_PATH;
    if (i == 0 && count > 1) {
      int first_ok = cd_first_entry_ok(m->fd, cd_off, end, zip_base);
      if (first_ok <= 0)
        return first_ok < 0 ? RVN_VFS_ERR_IO : RVN_VFS_ERR_FORMAT;
    }
    if (is_dir) {
      spans[i] = (struct zip_span){.local_off = entry.local_off, .comp = comp,
                                  .cd_entry_off = cd_entry_off, .min_end = min_end,
                                  .entry_index = SIZE_MAX};
      continue;
    }
    entry.raw_name = name;
    entry.raw_name_len = (uint16_t)name_len;
    err = add_entry(m, path, key, entry);
    if (err != RVN_VFS_OK)
      return err;
    spans[i] = (struct zip_span){.local_off = entry.local_off, .comp = comp,
                                 .min_end = min_end,
                                 .entry_index = m->count - 1};
  }
  if (off == end)
    return RVN_VFS_OK;
  int dsig = zip_cd_dsig_match(m->fd, off, end);
  return dsig < 0 ? RVN_VFS_ERR_IO : dsig > 0 ? RVN_VFS_OK : RVN_VFS_ERR_FORMAT;
}

static enum rvn_vfs_err zip_local_span(const struct rvn_vfs_mount *m,
                                      uint64_t local_off, uint64_t limit,
                                      uint16_t method, uint16_t flags,
                                      uint32_t crc32, uint64_t comp, uint64_t size,
                                      const char *raw_name, uint16_t raw_name_len,
                                      int check_supported, uint64_t *off);

static enum rvn_vfs_err walk_zip_directory(struct rvn_vfs_mount *m,
                                           uint64_t cd_off, uint64_t end,
                                           uint64_t zip_base,
                                           uint16_t count,
                                           uint32_t *probe_steps,
                                           uint64_t *out_min_local_off)
{
  struct zip_span *spans = malloc((size_t)count * sizeof *spans);
  if (!spans)
    return RVN_VFS_ERR_OOM;
  enum rvn_vfs_err err = read_zip_directory(m, cd_off, end, zip_base, count, spans,
                                            probe_steps);
  if (err == RVN_VFS_OK) {
    qsort(spans, count, sizeof *spans, compare_spans);
    for (unsigned i = 0; i < count; ++i) {
      uint64_t limit = i + 1 < count ? spans[i + 1].local_off : cd_off;
      if (spans[i].local_off == limit || spans[i].min_end > limit) {
        err = RVN_VFS_ERR_FORMAT;
        break;
      }
      uint64_t unused_off;
      if (spans[i].entry_index != SIZE_MAX) {
        struct vfs_entry *e = &m->entries[spans[i].entry_index];
        err = zip_local_span(m, spans[i].local_off, limit, e->method, e->flags,
                             e->crc32, spans[i].comp, e->info.size,
                             e->raw_name, e->raw_name_len, 0, &unused_off);
        if (err != RVN_VFS_OK)
          break;
        e->local_end = limit;
        continue;
      }
      uint8_t h[ZIP_CD_SIZE];
      char dir_name[RVN_VFS_MAX_PATH + 1];
      uint64_t header_off = spans[i].cd_entry_off;
      uint64_t name_off = header_off + sizeof h;
      if (!read_at(m->fd, header_off, h, sizeof h)) {
        err = RVN_VFS_ERR_IO;
        break;
      }
      uint16_t name_len = le16(h + 28);
      if (le32(h) != 0x02014b50u || !name_len ||
          name_len > sizeof dir_name || name_len > end - name_off) {
        err = RVN_VFS_ERR_FORMAT;
        break;
      }
      if (!read_at(m->fd, name_off, dir_name, name_len)) {
        err = RVN_VFS_ERR_IO;
        break;
      }
      err = zip_local_span(m, spans[i].local_off, limit, le16(h + 10),
                           le16(h + 8), le32(h + 16), le32(h + 20),
                           le32(h + 24), dir_name, name_len, 0, &unused_off);
      if (err != RVN_VFS_OK)
        break;
    }
  }
  if (err == RVN_VFS_OK) {
    *out_min_local_off = spans[0].local_off;
    err = check_unique_entries(m);
  }
  free(spans);
  return err;
}

#ifdef O_PATH
static enum rvn_vfs_err reopen_pinned_regular(int pfd, int *out_fd,
                                              struct stat *out_st)
{
  struct stat st_pre;
  if (fstat(pfd, &st_pre) < 0 || !S_ISREG(st_pre.st_mode) || st_pre.st_size < 0) {
    close(pfd);
    return RVN_VFS_ERR_IO;
  }
  char proc_path[64];
  int n = snprintf(proc_path, sizeof proc_path, "/proc/self/fd/%d", pfd);
  /* Reopen the pinned inode to prevent pathname races from opening a device.
     If /proc/self/fd is unavailable, fail closed with RVN_VFS_ERR_IO. */
  int fd = (n > 0 && (size_t)n < sizeof proc_path)
    ? open(proc_path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY) : -1;
  close(pfd);
  if (fd < 0)
    return RVN_VFS_ERR_IO;
  if (fstat(fd, out_st) < 0 || !S_ISREG(out_st->st_mode) || out_st->st_size < 0 ||
      out_st->st_dev != st_pre.st_dev || out_st->st_ino != st_pre.st_ino) {
    close(fd);
    return RVN_VFS_ERR_IO;
  }
  *out_fd = fd;
  return RVN_VFS_OK;
}
#endif

static enum rvn_vfs_err open_regular_at(int dirfd, const char *name,
                                       int follow_symlinks, int *out_fd,
                                       struct stat *out_st)
{
#ifdef O_PATH
  int pfd = openat(dirfd, name, O_PATH | O_CLOEXEC |
                   (follow_symlinks ? 0 : O_NOFOLLOW));
  if (pfd < 0)
    return errno == ENOENT ? RVN_VFS_ERR_NOT_FOUND : RVN_VFS_ERR_IO;
  return reopen_pinned_regular(pfd, out_fd, out_st);
#else
  (void)dirfd;
  (void)name;
  (void)follow_symlinks;
  (void)out_fd;
  (void)out_st;
  return RVN_VFS_ERR_UNSUPPORTED;
#endif
}

static enum rvn_vfs_err open_under_dir(const char *root_dir, const char *rel_path,
                                       int want_dir, int *out_fd,
                                       struct stat *out_st)
{
  char path[RVN_VFS_MAX_PATH + 1], key[RVN_VFS_MAX_PATH + 1];
  size_t len = strnlen(rel_path, RVN_VFS_MAX_PATH + 1);
  if (len > RVN_VFS_MAX_PATH ||
      normalize(rel_path, len, 0, path, key) != RVN_VFS_OK)
    return RVN_VFS_ERR_PATH;

#if defined(__linux__) && defined(SYS_openat2) && \
    defined(RESOLVE_BENEATH) && defined(RESOLVE_NO_SYMLINKS) && defined(O_PATH)
  int root_fd = open(root_dir, O_PATH | O_DIRECTORY | O_CLOEXEC);
  if (root_fd < 0)
    return errno == ENOENT ? RVN_VFS_ERR_NOT_FOUND : RVN_VFS_ERR_IO;

  struct open_how how = {.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS};
  if (want_dir) {
    how.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NONBLOCK;
    int fd = (int)syscall(SYS_openat2, root_fd, path, &how, sizeof how);
    if (fd >= 0) {
      close(root_fd);
      *out_fd = fd;
      return RVN_VFS_OK;
    }
  } else {
    how.flags = O_PATH | O_CLOEXEC;
    int pfd = (int)syscall(SYS_openat2, root_fd, path, &how, sizeof how);
    if (pfd >= 0) {
      close(root_fd);
      return reopen_pinned_regular(pfd, out_fd, out_st);
    }
  }
  int open_err = errno;
  close(root_fd);
  return open_err == ENOSYS ? RVN_VFS_ERR_UNSUPPORTED :
         (open_err == ENOENT ? RVN_VFS_ERR_NOT_FOUND : RVN_VFS_ERR_IO);
#else
  (void)root_dir;
  (void)want_dir;
  (void)out_fd;
  (void)out_st;
  return RVN_VFS_ERR_UNSUPPORTED;
#endif
}

static struct timespec stat_mtime(const struct stat *st)
{
#if defined(__APPLE__)
  return st->st_mtimespec;
#else
  return st->st_mtim;
#endif
}

static struct timespec stat_ctime(const struct stat *st)
{
#if defined(__APPLE__)
  return st->st_ctimespec;
#else
  return st->st_ctim;
#endif
}

static int stat_matches(const struct stat *st, uint64_t size, dev_t dev, ino_t ino,
                         struct timespec mtime, struct timespec ctime)
{
  struct timespec st_mtime_value = stat_mtime(st);
  struct timespec st_ctime_value = stat_ctime(st);
  return S_ISREG(st->st_mode) && st->st_size >= 0 &&
         (uint64_t)st->st_size == size &&
         st->st_dev == dev && st->st_ino == ino &&
         st_mtime_value.tv_sec == mtime.tv_sec &&
         st_mtime_value.tv_nsec == mtime.tv_nsec &&
         st_ctime_value.tv_sec == ctime.tv_sec &&
         st_ctime_value.tv_nsec == ctime.tv_nsec;
}

static int zip_stat_matches(const struct stat *st, const struct rvn_vfs_mount *m)
{
  return stat_matches(st, m->zip_size, m->dev, m->ino, m->mtime, m->ctime);
}

static enum rvn_vfs_err mount_zip_fd(struct rvn_vfs *vfs, int fd,
                                     const struct stat *st)
{
  struct rvn_vfs_mount *m = calloc(1, sizeof *m);
  if (!m) {
    close(fd);
    return RVN_VFS_ERR_OOM;
  }
  m->fd = fd;
  m->zip_size = (uint64_t)st->st_size;
  m->dev = st->st_dev;
  m->ino = st->st_ino;
  m->mtime = stat_mtime(st);
  m->ctime = stat_ctime(st);
  enum rvn_vfs_err dir_err = zip_directory(m);
  if (dir_err == RVN_VFS_OK) {
    struct stat st_after;
    if (fstat(m->fd, &st_after) < 0 || !zip_stat_matches(&st_after, m))
      dir_err = RVN_VFS_ERR_IO;
  }
  return finish_mount(vfs, m, dir_err);
}

enum rvn_vfs_err rvn_vfs_mount_zip(struct rvn_vfs *vfs, const char *zip_path)
{
  if (invalid_mount_args(vfs, zip_path))
    return RVN_VFS_ERR_ARG;
  if (vfs->mount_count == RVN_VFS_MAX_MOUNTS)
    return RVN_VFS_ERR_LIMIT;
  struct stat st;
  int fd;
  enum rvn_vfs_err err = open_regular_at(AT_FDCWD, zip_path, 1, &fd, &st);
  return err == RVN_VFS_OK ? mount_zip_fd(vfs, fd, &st) : err;
}

/* The caller retains fd. Each directory stream owns its separate descriptor. */
static enum rvn_vfs_err index_dir(struct rvn_vfs_mount *m, int fd,
                                  const char *parent, unsigned depth,
                                  size_t *other_entries)
{
  int scan = openat(fd, ".",
                    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (scan < 0)
    return RVN_VFS_ERR_IO;
  DIR *dir = fdopendir(scan);
  if (!dir) {
    close(scan);
    return RVN_VFS_ERR_IO;
  }
  enum rvn_vfs_err err = RVN_VFS_OK;
  while (err == RVN_VFS_OK) {
    errno = 0;
    struct dirent *de = readdir(dir);
    if (!de) {
      if (errno)
        err = RVN_VFS_ERR_IO;
      break;
    }
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
      continue;
    struct stat st;
    if (fstatat(fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
      err = RVN_VFS_ERR_IO;
      break;
    }
    if (!S_ISREG(st.st_mode)) {
      if (*other_entries == RVN_VFS_MAX_ENTRIES_PER_MOUNT) {
        err = RVN_VFS_ERR_LIMIT;
        break;
      }
      ++*other_entries;
      if (!S_ISDIR(st.st_mode))
        continue;
    }
    size_t base = strlen(parent), n = strlen(de->d_name);
    if (base + (base != 0) + n > RVN_VFS_MAX_PATH ||
        strchr(de->d_name, '\\')) {
      err = RVN_VFS_ERR_PATH;
      break;
    }
    char name[RVN_VFS_MAX_PATH + 1], path[RVN_VFS_MAX_PATH + 1];
    char key[RVN_VFS_MAX_PATH + 1];
    memcpy(name, parent, base);
    if (base)
      name[base++] = '/';
    memcpy(name + base, de->d_name, n + 1);
    err = normalize(name, base + n, 0, path, key);
    if (err != RVN_VFS_OK)
      break;
    if (S_ISDIR(st.st_mode)) {
      if (depth == RVN_VFS_MAX_DIR_DEPTH) {
        err = RVN_VFS_ERR_LIMIT;
        break;
      }
      int child = openat(fd, de->d_name,
                         O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
      if (child < 0) {
        err = RVN_VFS_ERR_IO;
        break;
      }
      err = index_dir(m, child, path, depth + 1, other_entries);
      close(child);
    } else if (st.st_size < 0) {
      err = RVN_VFS_ERR_IO;
    } else {
      struct vfs_entry e = {
        .info = {.size = (uint64_t)st.st_size},
        .dev = st.st_dev, .ino = st.st_ino, .mtime = stat_mtime(&st),
        .ctime = stat_ctime(&st)
      };
      err = add_entry(m, path, key, e);
    }
  }
  closedir(dir);
  return err;
}

static enum rvn_vfs_err mount_dir_fd(struct rvn_vfs *vfs, int fd)
{
  struct rvn_vfs_mount *m = calloc(1, sizeof *m);
  if (!m) {
    close(fd);
    return RVN_VFS_ERR_OOM;
  }
  m->fd = fd;
  size_t other_entries = 0;
  return finish_mount(vfs, m, index_dir(m, fd, "", 0, &other_entries));
}

enum rvn_vfs_err rvn_vfs_mount_dir(struct rvn_vfs *vfs, const char *dir_path)
{
  if (invalid_mount_args(vfs, dir_path))
    return RVN_VFS_ERR_ARG;
  if (vfs->mount_count == RVN_VFS_MAX_MOUNTS)
    return RVN_VFS_ERR_LIMIT;
  int fd = open(dir_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NONBLOCK);
  return fd < 0 ? RVN_VFS_ERR_IO : mount_dir_fd(vfs, fd);
}

enum rvn_vfs_err rvn_vfs_mount_zip_under(struct rvn_vfs *vfs,
                                         const char *root_dir,
                                         const char *rel_path)
{
  if (invalid_mount_args(vfs, root_dir) || !rel_path || !*rel_path)
    return RVN_VFS_ERR_ARG;
  if (vfs->mount_count == RVN_VFS_MAX_MOUNTS)
    return RVN_VFS_ERR_LIMIT;
  struct stat st;
  int fd;
  enum rvn_vfs_err err = open_under_dir(root_dir, rel_path, 0, &fd, &st);
  return err == RVN_VFS_OK ? mount_zip_fd(vfs, fd, &st) : err;
}

enum rvn_vfs_err rvn_vfs_mount_dir_under(struct rvn_vfs *vfs,
                                         const char *root_dir,
                                         const char *rel_path)
{
  if (invalid_mount_args(vfs, root_dir) || !rel_path || !*rel_path)
    return RVN_VFS_ERR_ARG;
  if (vfs->mount_count == RVN_VFS_MAX_MOUNTS)
    return RVN_VFS_ERR_LIMIT;
  int fd;
  enum rvn_vfs_err err = open_under_dir(root_dir, rel_path, 1, &fd, NULL);
  return err == RVN_VFS_OK ? mount_dir_fd(vfs, fd) : err;
}

static enum rvn_vfs_err lookup(const struct rvn_vfs *vfs, const char *rel_path,
                               const struct vfs_entry **out)
{
  char path[RVN_VFS_MAX_PATH + 1], key[RVN_VFS_MAX_PATH + 1];
  size_t len = strnlen(rel_path, RVN_VFS_MAX_PATH + 1);
  if (len > RVN_VFS_MAX_PATH)
    return RVN_VFS_ERR_PATH;
  enum rvn_vfs_err err = normalize(rel_path, len, 0, path, key);
  if (err != RVN_VFS_OK)
    return err;
  struct vfs_entry needle = {.key = key};
  for (uint32_t i = vfs->mount_count; i > 0; --i) {
    const struct rvn_vfs_mount *m = vfs->mounts[i - 1];
    if (!m->count)
      continue;
    const struct vfs_entry *e = bsearch(&needle, m->entries, m->count,
                                       sizeof *e, compare_entries);
    if (e) {
      *out = e;
      return RVN_VFS_OK;
    }
  }
  return RVN_VFS_ERR_NOT_FOUND;
}

enum rvn_vfs_err rvn_vfs_stat(const struct rvn_vfs *vfs, const char *rel_path,
                              struct rvn_vfs_entry_info *out)
{
  if (!vfs || !rel_path || !out)
    return RVN_VFS_ERR_ARG;
  const struct vfs_entry *e;
  enum rvn_vfs_err err = lookup(vfs, rel_path, &e);
  if (err == RVN_VFS_OK)
    *out = e->info;
  return err;
}

static enum rvn_vfs_err zip_local_span(const struct rvn_vfs_mount *m,
                                      uint64_t local_off, uint64_t limit,
                                      uint16_t method, uint16_t flags,
                                      uint32_t crc32, uint64_t comp, uint64_t size,
                                      const char *raw_name, uint16_t raw_name_len,
                                      int check_supported, uint64_t *off)
{
  uint8_t h[ZIP_LOCAL_SIZE];
  if (limit <= local_off || limit - local_off < sizeof h)
    return RVN_VFS_ERR_FORMAT;
  if (!read_at(m->fd, local_off, h, sizeof h))
    return RVN_VFS_ERR_IO;
  if (le32(h) != 0x04034b50u || le16(h + 8) != method)
    return RVN_VFS_ERR_FORMAT;
  uint16_t lfh_flags = le16(h + 6);
  if (lfh_flags != flags)
    return RVN_VFS_ERR_FORMAT;
  if (check_supported && (lfh_flags & ~ZIP_ALLOWED_FLAGS))
    return RVN_VFS_ERR_UNSUPPORTED;
  if (!zip_triad_match(h + 14, crc32, comp, size) &&
      !((lfh_flags & 8u) && zip_triad_match(h + 14, 0, 0, 0)))
    return RVN_VFS_ERR_FORMAT;
  uint16_t name_len = le16(h + 26);
  uint64_t name_off = local_off + sizeof h;
  uint64_t data_off = name_off + name_len + le16(h + 28);
  char name[RVN_VFS_MAX_PATH + 1];
  if (name_len != raw_name_len || name_len > sizeof name || data_off > limit ||
      comp > limit - data_off || (check_supported && size > limit - data_off))
    return RVN_VFS_ERR_FORMAT;
  if (!read_at(m->fd, name_off, name, name_len))
    return RVN_VFS_ERR_IO;
  if (memcmp(name, raw_name, name_len))
    return RVN_VFS_ERR_FORMAT;
  if (lfh_flags & 8u) {
    uint64_t dd_off = data_off + comp;
    uint64_t available = limit - dd_off;
    uint8_t dd[16];
    if (available < 12)
      return RVN_VFS_ERR_FORMAT;
    size_t len = available >= sizeof dd ? sizeof dd : (size_t)available;
    if (!read_at(m->fd, dd_off, dd, len))
      return RVN_VFS_ERR_IO;
    if (!(len == sizeof dd && le32(dd) == 0x08074b50u &&
          zip_triad_match(dd + 4, crc32, comp, size)) &&
        !zip_triad_match(dd, crc32, comp, size))
      return RVN_VFS_ERR_FORMAT;
  }
  *off = data_off;
  return RVN_VFS_OK;
}

static enum rvn_vfs_err zip_data(const struct rvn_vfs_mount *m,
                                const struct vfs_entry *e, uint64_t *off)
{
  return zip_local_span(m, e->local_off, e->local_end, e->method, e->flags,
                        e->crc32, e->info.size, e->info.size, e->raw_name,
                        e->raw_name_len, 1, off);
}

static uint32_t zip_crc32(const uint8_t *buf, size_t len)
{
  /* Four-bit table for the reflected IEEE polynomial 0xedb88320. */
  static const uint32_t table[] = {
    0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu,
    0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
    0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu,
    0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu
  };
  uint32_t crc = UINT32_MAX;
  for (size_t i = 0; i < len; ++i) {
    crc ^= buf[i];
    crc = (crc >> 4) ^ table[crc & 15u];
    crc = (crc >> 4) ^ table[crc & 15u];
  }
  return ~crc;
}

static enum rvn_vfs_err open_loose(int root, const char *path, int *out,
                                   struct stat *st)
{
  char copy[RVN_VFS_MAX_PATH + 1];
  strcpy(copy, path);
  int fd = root;
  char *part = copy;
  for (;;) {
    char *next = strchr(part, '/');
    if (!next)
      break;
    *next = '\0';
    int child = openat(fd, part, O_RDONLY | O_NOFOLLOW | O_CLOEXEC |
                       O_NONBLOCK | O_DIRECTORY);
    if (fd != root)
      close(fd);
    if (child < 0)
      return RVN_VFS_ERR_IO;
    fd = child;
    part = next + 1;
  }
  int child;
  enum rvn_vfs_err err = open_regular_at(fd, part, 0, &child, st);
  if (fd != root)
    close(fd);
  if (err != RVN_VFS_OK)
    return err;
  *out = child;
  return RVN_VFS_OK;
}

static int loose_stat_matches(const struct stat *st, const struct vfs_entry *e)
{
  return stat_matches(st, e->info.size, e->dev, e->ino, e->mtime, e->ctime);
}

enum rvn_vfs_err rvn_vfs_read(const struct rvn_vfs *vfs, const char *rel_path,
                              size_t max_bytes, uint8_t **out_buf, size_t *out_len)
{
  if (!vfs || !rel_path || !out_buf || !out_len)
    return RVN_VFS_ERR_ARG;
  const struct vfs_entry *e;
  enum rvn_vfs_err err = lookup(vfs, rel_path, &e);
  if (err != RVN_VFS_OK)
    return err;
  if (max_bytes > RVN_VFS_HARD_MAX_READ)
    max_bytes = RVN_VFS_HARD_MAX_READ;
  const struct rvn_vfs_mount *m = vfs->mounts[e->info.mount_index];
  if (e->info.is_zip && ((e->flags & ~ZIP_ALLOWED_FLAGS) || e->method))
    return RVN_VFS_ERR_UNSUPPORTED;
  if (e->info.size > max_bytes)
    return RVN_VFS_ERR_LIMIT;
  size_t len = (size_t)e->info.size;
  int fd = m->fd;
  uint64_t off = 0;
  if (e->info.is_zip) {
    struct stat st_before;
    if (fstat(m->fd, &st_before) < 0 || !zip_stat_matches(&st_before, m))
      return RVN_VFS_ERR_IO;
    err = zip_data(m, e, &off);
    if (err != RVN_VFS_OK) {
      struct stat st_after;
      if (fstat(m->fd, &st_after) < 0 || !zip_stat_matches(&st_after, m))
        return RVN_VFS_ERR_IO;
      return err;
    }
  } else {
    struct stat st;
    err = open_loose(m->fd, e->info.path, &fd, &st);
    if (err != RVN_VFS_OK)
      return err;
    if (!loose_stat_matches(&st, e)) {
      close(fd);
      return RVN_VFS_ERR_IO;
    }
  }

  uint8_t *buf = malloc(len ? len : 1);
  if (!buf) {
    err = RVN_VFS_ERR_OOM;
  } else if (!read_at(fd, off, buf, len)) {
    err = RVN_VFS_ERR_IO;
  } else if (e->info.is_zip) {
    struct stat st_after;
    if (fstat(m->fd, &st_after) < 0 || !zip_stat_matches(&st_after, m))
      err = RVN_VFS_ERR_IO;
    else if (zip_crc32(buf, len) != e->crc32)
      err = RVN_VFS_ERR_FORMAT;
  } else {
    uint8_t extra;
    ssize_t n;
    do {
      n = pread(fd, &extra, 1, (off_t)len);
    } while (n < 0 && errno == EINTR);
    struct stat st_after;
    if (n != 0 || fstat(fd, &st_after) < 0 || !loose_stat_matches(&st_after, e))
      err = RVN_VFS_ERR_IO;
  }
  if (!e->info.is_zip)
    close(fd);
  if (err != RVN_VFS_OK) {
    free(buf);
    return err;
  }
  *out_buf = buf;
  *out_len = len;
  return RVN_VFS_OK;
}

static int compare_list(const void *a, const void *b)
{
  const struct vfs_entry *const *ea = a, *const *eb = b;
  int key_order = strcmp((*ea)->key, (*eb)->key);
  if (key_order)
    return key_order;
  /* Mount indexes are bounded by RVN_VFS_MAX_MOUNTS. */
  return (int)(*eb)->info.mount_index - (int)(*ea)->info.mount_index;
}

static int matches_prefix(const char *key, const char *prefix, size_t len)
{
  return !len || (!strncmp(key, prefix, len) && (!key[len] || key[len] == '/'));
}

enum rvn_vfs_err rvn_vfs_list(const struct rvn_vfs *vfs, const char *prefix,
                              struct rvn_vfs_entry_info **out_entries,
                              size_t *out_count)
{
  if (!vfs || !prefix || !out_entries || !out_count)
    return RVN_VFS_ERR_ARG;
  char path[RVN_VFS_MAX_PATH + 1], key[RVN_VFS_MAX_PATH + 1];
  size_t input_len = strnlen(prefix, RVN_VFS_MAX_PATH + 1);
  if (input_len > RVN_VFS_MAX_PATH)
    return RVN_VFS_ERR_PATH;
  enum rvn_vfs_err err = normalize(prefix, input_len, 1, path, key);
  if (err != RVN_VFS_OK)
    return err;
  size_t len = strlen(key), total = 0;
  for (uint32_t i = 0; i < vfs->mount_count; ++i) {
    const struct rvn_vfs_mount *m = vfs->mounts[i];
    for (size_t j = 0; j < m->count; ++j)
      total += matches_prefix(m->entries[j].key, key, len);
  }
  if (!total) {
    *out_entries = NULL;
    *out_count = 0;
    return RVN_VFS_OK;
  }
  const struct vfs_entry **found = malloc(total * sizeof *found);
  if (!found)
    return RVN_VFS_ERR_OOM;
  size_t n = 0;
  for (uint32_t i = 0; i < vfs->mount_count; ++i) {
    const struct rvn_vfs_mount *m = vfs->mounts[i];
    for (size_t j = 0; j < m->count; ++j) {
      if (matches_prefix(m->entries[j].key, key, len))
        found[n++] = &m->entries[j];
    }
  }
  qsort(found, n, sizeof *found, compare_list);
  size_t unique = 1;
  for (size_t i = 1; i < n; ++i)
    unique += strcmp(found[i - 1]->key, found[i]->key) != 0;
  struct rvn_vfs_entry_info *entries = malloc(unique * sizeof *entries);
  if (!entries) {
    free(found);
    return RVN_VFS_ERR_OOM;
  }
  size_t written = 0;
  for (size_t i = 0; i < n; ++i) {
    if (!i || strcmp(found[i - 1]->key, found[i]->key))
      entries[written++] = found[i]->info;
  }
  free(found);
  *out_entries = entries;
  *out_count = written;
  return RVN_VFS_OK;
}
