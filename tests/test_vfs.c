/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include "vfs/vfs.h"

#include <fcntl.h>
#include <ftw.h>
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

#define CHECK(cond) do { \
  if (!(cond)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; } \
} while (0)

#ifdef RVN_TEST_WRAP_MALLOC
static int fail_next_allocation;

void *__real_malloc(size_t size);

void *__wrap_malloc(size_t size)
{
  if (fail_next_allocation) {
    fail_next_allocation = 0;
    return NULL;
  }
  return __real_malloc(size);
}
#endif

#ifdef O_PATH
struct fixture_entry {
  const char *name;
  const char *data;
  uint16_t method;
  uint16_t flags;
};

struct fixture {
  uint8_t bytes[2048];
  size_t local[8], central[8], eocd, len;
};

static void put16(uint8_t *b, uint16_t v)
{
  b[0] = (uint8_t)v;
  b[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *b, uint32_t v)
{
  put16(b, (uint16_t)v);
  put16(b + 2, (uint16_t)(v >> 16));
}

static uint32_t fixture_crc32_bytes(const void *data, size_t len)
{
  const uint8_t *bytes = data;
  uint32_t crc = UINT32_MAX;
  for (size_t i = 0; i < len; ++i) {
    crc ^= bytes[i];
    for (unsigned bit = 0; bit < 8; ++bit)
      crc = (crc >> 1) ^ ((crc & 1u) ? 0xedb88320u : 0);
  }
  return ~crc;
}

static uint32_t fixture_crc32(const char *data)
{
  return fixture_crc32_bytes(data, strlen(data));
}

static void make_zip(struct fixture *f, const struct fixture_entry *entries,
                     uint16_t count)
{
  *f = (struct fixture){0};
  size_t off = 0;
  for (unsigned i = 0; i < count; ++i) {
    uint8_t *p = f->bytes + off;
    size_t name = strlen(entries[i].name), data = strlen(entries[i].data);
    f->local[i] = off;
    put32(p, 0x04034b50u);
    put16(p + 4, 20);
    put16(p + 6, entries[i].flags);
    put16(p + 8, entries[i].method);
    put32(p + 14, fixture_crc32(entries[i].data));
    put32(p + 18, (uint32_t)data);
    put32(p + 22, (uint32_t)data);
    put16(p + 26, (uint16_t)name);
    memcpy(p + 30, entries[i].name, name);
    memcpy(p + 30 + name, entries[i].data, data);
    off += 30 + name + data;
  }
  size_t cd = off;
  for (unsigned i = 0; i < count; ++i) {
    uint8_t *p = f->bytes + off;
    size_t name = strlen(entries[i].name), data = strlen(entries[i].data);
    f->central[i] = off;
    put32(p, 0x02014b50u);
    put16(p + 4, 20);
    put16(p + 6, 20);
    put16(p + 8, entries[i].flags);
    put16(p + 10, entries[i].method);
    put32(p + 16, fixture_crc32(entries[i].data));
    put32(p + 20, (uint32_t)data);
    put32(p + 24, (uint32_t)data);
    put16(p + 28, (uint16_t)name);
    put32(p + 42, (uint32_t)f->local[i]);
    memcpy(p + 46, entries[i].name, name);
    off += 46 + name;
  }
  uint8_t *p = f->bytes + off;
  f->eocd = off;
  put32(p, 0x06054b50u);
  put16(p + 8, count);
  put16(p + 10, count);
  put32(p + 12, (uint32_t)(off - cd));
  put32(p + 16, (uint32_t)cd);
  f->len = off + 22;
}

static void insert_zip64_locator(struct fixture *f)
{
  size_t old_eocd = f->eocd;
  uint8_t *z64 = f->bytes + old_eocd;
  memmove(z64 + 76, z64, f->len - old_eocd);
  memset(z64, 0, 76);
  put32(z64, 0x06064b50u);
  put32(z64 + 4, 44);
  put32(z64 + 56, 0x07064b50u);
  put32(z64 + 64, (uint32_t)old_eocd);
  put32(z64 + 68, (uint32_t)((uint64_t)old_eocd >> 32));
  put32(z64 + 72, 1);
  f->eocd += 76;
  f->len += 76;
}

static void make_disjoint_zip64(struct fixture *z64, const struct fixture *good,
                                size_t comment_off)
{
  *z64 = *good;
  insert_zip64_locator(z64);
  uint8_t *record = z64->bytes + good->eocd;
  put32(record + 24, 1);
  put32(record + 32, 1);
  put32(record + 40, (uint32_t)(good->eocd - good->central[0]));
  put32(record + 48, (uint32_t)(comment_off + good->central[0]));
  put32(record + 64, (uint32_t)(comment_off + good->eocd));
  put32(z64->bytes + z64->central[0] + 42,
        (uint32_t)(comment_off + good->local[0]));
  put32(z64->bytes + z64->eocd + 16, UINT32_MAX);
}

#endif

static int save_file(const char *path, const void *data, size_t len)
{
  FILE *fp = fopen(path, "wb");
  if (!fp)
    return 0;
  int ok = fwrite(data, 1, len, fp) == len;
  return fclose(fp) == 0 && ok;
}

static int join(char *path, size_t cap, const char *root, const char *name)
{
  int n = snprintf(path, cap, "%s/%s", root, name);
  return n >= 0 && (size_t)n < cap;
}

static enum rvn_vfs_err read_result(const struct rvn_vfs *vfs,
                                    const char *path, size_t limit)
{
  uint8_t marker, *buf = &marker;
  size_t size = 42;
  enum rvn_vfs_err err = rvn_vfs_read(vfs, path, limit, &buf, &size);
  if (err == RVN_VFS_OK)
    free(buf);
  else if (buf != &marker || size != 42)
    return (enum rvn_vfs_err)-1;
  return err;
}

#ifdef O_PATH
static int read_is(const struct rvn_vfs *vfs, const char *path, const char *want)
{
  uint8_t *buf;
  size_t len;
  if (rvn_vfs_read(vfs, path, strlen(want), &buf, &len) != RVN_VFS_OK)
    return 0;
  int ok = len == strlen(want) && !memcmp(buf, want, len);
  free(buf);
  return ok;
}

#endif

static int list_is(const struct rvn_vfs *vfs, const char *prefix,
                   const char *const *paths, size_t count)
{
  struct rvn_vfs_entry_info *entries;
  size_t len;
  if (rvn_vfs_list(vfs, prefix, &entries, &len) != RVN_VFS_OK)
    return 0;
  int ok = len == count;
  for (size_t i = 0; ok && i < len; ++i)
    ok = !strcmp(entries[i].path, paths[i]);
  free(entries);
  return ok;
}

#ifdef O_PATH
#if defined(__linux__) && defined(SYS_openat2) && \
    defined(RESOLVE_BENEATH) && defined(RESOLVE_NO_SYMLINKS) && defined(RVN_TEST_WRAP_MALLOC)
static int next_unused_fd(int anchor_fd)
{
  int fd = dup(anchor_fd);
  if (fd >= 0)
    close(fd);
  return fd;
}
#endif

static int mount_under_tests(const char *root)
{
  char under[4096], path[4096], missing_root[4096];
  CHECK(join(under, sizeof under, root, "under"));
  CHECK(!mkdir(under, 0700));
  const char *dirs[] = {"sub", "sub/nested_dir", "dir_top"};
  for (size_t i = 0; i < sizeof dirs / sizeof *dirs; ++i) {
    CHECK(join(path, sizeof path, under, dirs[i]));
    CHECK(!mkdir(path, 0700));
  }
  CHECK(join(path, sizeof path, under, "dir_top/top.txt"));
  CHECK(save_file(path, "top", 3));
  CHECK(join(path, sizeof path, under, "sub/nested_dir/nested.txt"));
  CHECK(save_file(path, "nested", 6));

  struct fixture f;
  const struct fixture_entry base[] = {{"base.txt", "base", 0, 0}};
  const struct fixture_entry nested[] = {{"nested-zip.txt", "archive", 0, 0}};
  make_zip(&f, base, 1);
  CHECK(join(path, sizeof path, under, "base.zip"));
  CHECK(save_file(path, f.bytes, f.len));
  make_zip(&f, nested, 1);
  CHECK(join(path, sizeof path, under, "sub/nested.zip"));
  CHECK(save_file(path, f.bytes, f.len));

  CHECK(join(path, sizeof path, under, "sub_link"));
  CHECK(!symlink("sub", path));
  CHECK(join(path, sizeof path, under, "zip_link"));
  CHECK(!symlink("base.zip", path));
  CHECK(join(path, sizeof path, under, "dir_link"));
  CHECK(!symlink("dir_top", path));
  CHECK(join(missing_root, sizeof missing_root, under, "missing"));

  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
  enum rvn_vfs_err (*const mounts[])(struct rvn_vfs *, const char *, const char *) = {
    rvn_vfs_mount_zip_under, rvn_vfs_mount_dir_under
  };
  const char *bad_paths[] = {".", "../x", "/abs", "a/../b", ":bad"};
  for (size_t i = 0; i < sizeof mounts / sizeof *mounts; ++i) {
    CHECK(mounts[i](NULL, under, "sub") == RVN_VFS_ERR_ARG);
    CHECK(mounts[i](&vfs, NULL, "sub") == RVN_VFS_ERR_ARG);
    CHECK(mounts[i](&vfs, "", "sub") == RVN_VFS_ERR_ARG);
    CHECK(mounts[i](&vfs, under, NULL) == RVN_VFS_ERR_ARG);
    CHECK(mounts[i](&vfs, under, "") == RVN_VFS_ERR_ARG);
    for (size_t j = 0; j < sizeof bad_paths / sizeof *bad_paths; ++j)
      CHECK(mounts[i](&vfs, under, bad_paths[j]) == RVN_VFS_ERR_PATH);
  }
#if defined(__linux__) && defined(SYS_openat2) && \
    defined(RESOLVE_BENEATH) && defined(RESOLVE_NO_SYMLINKS)
  for (size_t i = 0; i < sizeof mounts / sizeof *mounts; ++i) {
    CHECK(mounts[i](&vfs, missing_root, "sub") == RVN_VFS_ERR_NOT_FOUND);
    CHECK(mounts[i](&vfs, under, "missing/leaf") == RVN_VFS_ERR_NOT_FOUND);
    CHECK(mounts[i](&vfs, under, "sub/missing") == RVN_VFS_ERR_NOT_FOUND);
  }
  CHECK(rvn_vfs_mount_zip_under(&vfs, under, "sub_link/nested.zip") == RVN_VFS_ERR_IO);
  CHECK(rvn_vfs_mount_dir_under(&vfs, under, "sub_link/nested_dir") == RVN_VFS_ERR_IO);
  CHECK(rvn_vfs_mount_zip_under(&vfs, under, "zip_link") == RVN_VFS_ERR_IO);
  CHECK(rvn_vfs_mount_dir_under(&vfs, under, "dir_link") == RVN_VFS_ERR_IO);
  CHECK(!vfs.mount_count);

#ifdef RVN_TEST_WRAP_MALLOC
  int anchor = open(under, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  CHECK(anchor >= 0);
  int baseline = next_unused_fd(anchor);
  CHECK(baseline >= 0);
  fail_next_allocation = 1;
  CHECK(rvn_vfs_mount_zip_under(&vfs, under, "sub/nested.zip") == RVN_VFS_ERR_OOM);
  CHECK(!vfs.mount_count && next_unused_fd(anchor) == baseline);
  fail_next_allocation = 1;
  CHECK(rvn_vfs_mount_dir_under(&vfs, under, "sub/nested_dir") == RVN_VFS_ERR_OOM);
  CHECK(!vfs.mount_count && next_unused_fd(anchor) == baseline);
  CHECK(close(anchor) == 0);
#endif

  CHECK(rvn_vfs_mount_zip_under(&vfs, under, "base.zip") == RVN_VFS_OK);
  CHECK(read_is(&vfs, "base.txt", "base"));
  CHECK(rvn_vfs_mount_zip_under(&vfs, under, "sub/nested.zip") == RVN_VFS_OK);
  CHECK(read_is(&vfs, "nested-zip.txt", "archive"));
  CHECK(rvn_vfs_mount_dir_under(&vfs, under, "dir_top") == RVN_VFS_OK);
  CHECK(read_is(&vfs, "top.txt", "top"));
  CHECK(rvn_vfs_mount_dir_under(&vfs, under, "sub/nested_dir") == RVN_VFS_OK);
  CHECK(read_is(&vfs, "nested.txt", "nested"));
  CHECK(rvn_vfs_mount_dir_under(&vfs, under, "sub\\nested_dir") == RVN_VFS_OK);
  CHECK(vfs.mount_count == 5 && read_is(&vfs, "nested.txt", "nested"));
  while (vfs.mount_count < RVN_VFS_MAX_MOUNTS)
    CHECK(rvn_vfs_mount_dir_under(&vfs, under, "dir_top") == RVN_VFS_OK);
  CHECK(rvn_vfs_mount_dir_under(&vfs, under, "dir_top") == RVN_VFS_ERR_LIMIT);
  CHECK(rvn_vfs_mount_zip_under(&vfs, under, "base.zip") == RVN_VFS_ERR_LIMIT);
  CHECK(vfs.mount_count == RVN_VFS_MAX_MOUNTS);
#else
  CHECK(rvn_vfs_mount_zip_under(&vfs, under, "base.zip") == RVN_VFS_ERR_UNSUPPORTED);
  CHECK(rvn_vfs_mount_dir_under(&vfs, under, "dir_top") == RVN_VFS_ERR_UNSUPPORTED);
  CHECK(!vfs.mount_count);
#endif
  rvn_vfs_destroy(&vfs);
  return 0;
}

static int overlays(const char *root, struct rvn_vfs *vfs)
{
  char zip[4096], loose[4096], folder[4096], a[4096], b[4096], outside[4096];
  CHECK(join(zip, sizeof zip, root, "base.zip"));
  CHECK(join(loose, sizeof loose, root, "loose"));
  CHECK(join(folder, sizeof folder, loose, "a"));
  CHECK(join(a, sizeof a, folder, "ITEM"));
  CHECK(join(b, sizeof b, loose, "skip"));
  CHECK(join(outside, sizeof outside, root, "outside"));
  CHECK(!mkdir(loose, 0700) && !mkdir(folder, 0700));
  CHECK(save_file(a, "override", 8) && save_file(outside, "outside!", 8));
  CHECK(!symlink(outside, b));

  const struct fixture_entry files[] = {
    {"Zed", "z", 0, 0}, {"A/", "", 0, 0},
    {"A\\./item", "base", 0, 0}, {"A//Other", "o", 0, 0},
    {"aA", "aa", 0, 0}, {"zero", "", 0, 0},
    {"encrypted", "e", 0, 1}, {"packed", "p", 8, 0}
  };
  struct fixture f;
  make_zip(&f, files, sizeof files / sizeof *files);
  /* False EOCD signature inside a real comment. */
  put16(f.bytes + f.eocd + 20, 8);
  put32(f.bytes + f.len, 0x06054b50u);
  f.len += 8;
  CHECK(save_file(zip, f.bytes, f.len));
#ifdef RVN_TEST_WRAP_MALLOC
  fail_next_allocation = 1;
  CHECK(rvn_vfs_mount_zip(vfs, zip) == RVN_VFS_ERR_OOM && !vfs->mount_count);
#endif
  CHECK(rvn_vfs_mount_zip(vfs, zip) == RVN_VFS_OK);
  struct rvn_vfs_entry_info info;
  CHECK(rvn_vfs_stat(vfs, "a\\.//ITEM", &info) == RVN_VFS_OK);
  CHECK(!strcmp(info.path, "A/item") && info.size == 4 && info.is_zip &&
        info.mount_index == 0);
  const char *old_path = info.path;
  CHECK(read_is(vfs, "a/Item", "base") && read_is(vfs, "zero", ""));
  CHECK(read_result(vfs, "a/Item", 3) == RVN_VFS_ERR_LIMIT);
  CHECK(read_result(vfs, "a/Item", 0) == RVN_VFS_ERR_LIMIT);
  CHECK(read_result(vfs, "encrypted", 100) == RVN_VFS_ERR_UNSUPPORTED);
  CHECK(read_result(vfs, "packed", 100) == RVN_VFS_ERR_UNSUPPORTED);
#ifdef RVN_TEST_WRAP_MALLOC
  fail_next_allocation = 1;
  CHECK(read_result(vfs, "a/Item", 4) == RVN_VFS_ERR_OOM);
#endif

  CHECK(rvn_vfs_mount_dir(vfs, loose) == RVN_VFS_OK);
  CHECK(rvn_vfs_stat(vfs, "./A//item", &info) == RVN_VFS_OK);
  CHECK(!strcmp(info.path, "a/ITEM") && info.size == 8 && !info.is_zip &&
        info.mount_index == 1 && !strcmp(old_path, "A/item"));
  CHECK(read_is(vfs, "A/ITEM", "override"));
  CHECK(read_result(vfs, "skip", 100) == RVN_VFS_ERR_NOT_FOUND);
  CHECK(rvn_vfs_stat(vfs, "missing", &info) == RVN_VFS_ERR_NOT_FOUND);
  const char *all[] = {"a/ITEM", "A/Other", "aA", "encrypted", "packed", "Zed", "zero"};
  CHECK(list_is(vfs, "", all, 7) && list_is(vfs, ".", all, 7));
  CHECK(list_is(vfs, "./A//", all, 2) && list_is(vfs, "A\\item", all, 1));
  CHECK(list_is(vfs, "missing", NULL, 0));
  CHECK(rvn_vfs_stat(vfs, "A", &info) == RVN_VFS_ERR_NOT_FOUND);

  const char *bad[] = {"", ".", "/", "\\A", "x:/y", ":r", "a/../r",
    "a\x1f" "b", "a\x7f" "b"};
  for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i)
    CHECK(rvn_vfs_stat(vfs, bad[i], &info) == RVN_VFS_ERR_PATH);
  struct rvn_vfs_entry_info *unused;
  size_t size;
  CHECK(rvn_vfs_list(vfs, "../a", &unused, &size) == RVN_VFS_ERR_PATH);
  CHECK(rvn_vfs_list(vfs, NULL, &unused, &size) == RVN_VFS_ERR_ARG);
  CHECK(rvn_vfs_stat(vfs, "zed", NULL) == RVN_VFS_ERR_ARG);
  CHECK(rvn_vfs_read(vfs, "zed", 1, NULL, &size) == RVN_VFS_ERR_ARG);
  CHECK(rvn_vfs_mount_dir(vfs, "") == RVN_VFS_ERR_ARG);
  CHECK(rvn_vfs_mount_zip(NULL, zip) == RVN_VFS_ERR_ARG);

  CHECK(join(b, sizeof b, folder, "item"));
  CHECK(save_file(b, "collision", 9));
  CHECK(rvn_vfs_mount_dir(vfs, loose) == RVN_VFS_ERR_AMBIGUOUS);
  CHECK(vfs->mount_count == 2 && !unlink(b));
  struct stat st_orig;
  CHECK(stat(a, &st_orig) == 0);
  struct timespec times[2];
#if defined(__APPLE__)
  times[0] = st_orig.st_atimespec;
  struct timespec mtime = st_orig.st_mtimespec;
#else
  times[0] = st_orig.st_atim;
  struct timespec mtime = st_orig.st_mtim;
#endif
  times[1] = mtime;
  ++times[1].tv_sec;
  CHECK(save_file(a, "in-place", 8));
  CHECK(utimensat(AT_FDCWD, a, times, 0) == 0);
  CHECK(read_result(vfs, "a/item", 100) == RVN_VFS_ERR_IO);

  CHECK(save_file(b, "replaced", 8));
  times[1] = mtime;
  CHECK(utimensat(AT_FDCWD, b, times, 0) == 0);
  CHECK(rename(b, a) == 0);
  CHECK(read_result(vfs, "a/item", 100) == RVN_VFS_ERR_IO);

  CHECK(save_file(a, "drift", 5));
  CHECK(read_result(vfs, "a/item", 100) == RVN_VFS_ERR_IO);
  CHECK(save_file(a, "grown-past-limit", 16));
  CHECK(read_result(vfs, "a/item", 10) == RVN_VFS_ERR_IO);
  CHECK(!unlink(a));
  CHECK(read_result(vfs, "a/item", 100) == RVN_VFS_ERR_NOT_FOUND);
  CHECK(!mkfifo(a, 0600));
  CHECK(read_result(vfs, "a/item", 100) == RVN_VFS_ERR_IO);
  CHECK(rvn_vfs_mount_zip(vfs, a) == RVN_VFS_ERR_IO);
  CHECK(!unlink(a) && !symlink(outside, a));
  CHECK(read_result(vfs, "a/item", 100) == RVN_VFS_ERR_IO);
  CHECK(!unlink(a) && !rmdir(folder));
  CHECK(join(b, sizeof b, root, "external"));
  CHECK(!mkdir(b, 0700) && !symlink(b, folder));
  CHECK(join(a, sizeof a, b, "ITEM") && save_file(a, "outside!", 8));
  CHECK(read_result(vfs, "a/item", 100) == RVN_VFS_ERR_IO);

  CHECK(join(b, sizeof b, loose, "large"));
  int fd = open(b, O_WRONLY | O_CREAT | O_EXCL, 0600);
  CHECK(fd >= 0);
  int sized = ftruncate(fd, RVN_VFS_HARD_MAX_READ + 1) == 0;
  CHECK(!close(fd) && sized);
  CHECK(rvn_vfs_mount_dir(vfs, loose) == RVN_VFS_OK);
  CHECK(read_result(vfs, "large", SIZE_MAX) == RVN_VFS_ERR_LIMIT);
  while (vfs->mount_count < RVN_VFS_MAX_MOUNTS)
    CHECK(rvn_vfs_mount_dir(vfs, loose) == RVN_VFS_OK);
  CHECK(rvn_vfs_mount_dir(vfs, loose) == RVN_VFS_ERR_LIMIT);
  CHECK(rvn_vfs_mount_zip(vfs, zip) == RVN_VFS_ERR_LIMIT);
  return 0;
}

static int bad_archive(const char *path, const struct fixture *f,
                       enum rvn_vfs_err want)
{
  if (!save_file(path, f->bytes, f->len))
    return 0;
  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
  enum rvn_vfs_err err = rvn_vfs_mount_zip(&vfs, path);
  int ok = err == want && vfs.mount_count == 0;
  rvn_vfs_destroy(&vfs);
  return ok;
}

static int zip_directories(const char *root, struct rvn_vfs *vfs)
{
  char zip[4096], lower[4096];
  CHECK(join(zip, sizeof zip, root, "directories.zip"));
  CHECK(join(lower, sizeof lower, root, "directory-base.zip"));
  const struct fixture_entry base[] = {{"dir", "lower", 0, 0}};
  const struct fixture_entry dirs[] = {
    {"dir/", "\x03\x01", 8, 0}, {"back\\", "", 0, 0}
  };
  struct fixture f;
  make_zip(&f, base, 1);
  CHECK(save_file(lower, f.bytes, f.len));

  make_zip(&f, dirs, 2);
  /* Finish the two-byte raw Deflate stream for an empty payload. */
  f.bytes[f.local[1] - 1] = 0;
  put32(f.bytes + f.local[0] + 14, 0);
  put32(f.bytes + f.local[0] + 22, 0);
  put32(f.bytes + f.central[0] + 16, 0);
  put32(f.bytes + f.central[0] + 24, 0);
  CHECK(save_file(zip, f.bytes, f.len));
  CHECK(rvn_vfs_mount_zip(vfs, zip) == RVN_VFS_OK);
  CHECK(list_is(vfs, "", NULL, 0));
  rvn_vfs_destroy(vfs);

  CHECK(rvn_vfs_mount_zip(vfs, lower) == RVN_VFS_OK);
  CHECK(rvn_vfs_mount_zip(vfs, zip) == RVN_VFS_OK);
  const char *paths[] = {"dir"};
  CHECK(list_is(vfs, "", paths, 1) && read_is(vfs, "dir", "lower"));
  rvn_vfs_destroy(vfs);

  put32(f.bytes + f.central[0] + 24, 1);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
  put32(f.bytes + f.central[0] + 24, 0);
  put32(f.bytes + f.central[1] + 20, 1);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));

  const struct fixture_entry adjacent[] = {
    {"dir/", "", 0, 0}, {"next", "x", 0, 0}
  };
  make_zip(&f, adjacent, 2);
  put16(f.bytes + f.local[0] + 28, 1);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
  put16(f.bytes + f.local[0] + 28, 0);
  f.bytes[f.local[0]] ^= 0x80;
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
  f.bytes[f.local[0]] ^= 0x80;
  f.bytes[f.local[0] + 30] ^= 0x20;
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
  return 0;
}

static int malformed(const char *root)
{
  char zip[4096];
  CHECK(join(zip, sizeof zip, root, "malformed.zip"));
  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_ERR_NOT_FOUND);
  CHECK(rvn_vfs_mount_dir(&vfs, zip) == RVN_VFS_ERR_IO);
  const struct fixture_entry one[] = {{"sample", "abc", 0, 0}};
  struct fixture good, f;
  make_zip(&good, one, 1);
  size_t c = good.central[0], e = good.eocd;
  make_zip(&f, NULL, 0);
  CHECK(save_file(zip, f.bytes, f.len));
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
  CHECK(list_is(&vfs, "", NULL, 0));
  rvn_vfs_destroy(&vfs);

  /* An empty EOCD in the comment cannot mask a malformed archive. */
  f = good;
  put16(f.bytes + e + 20, 22);
  put32(f.bytes + f.len, 0x06054b50u);
  f.len += 22;
  f.bytes[c] ^= 0x80;
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
  f.bytes[c] = good.bytes[c];
  put32(f.bytes + e + 16, UINT32_MAX);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_UNSUPPORTED));

  const struct {
    uint16_t local, central;
    enum rvn_vfs_err expected;
  } flag_cases[] = {
    {0x0020, 0x0020, RVN_VFS_ERR_UNSUPPORTED},
    {0x0800, 0, RVN_VFS_ERR_FORMAT},
    {0x0020, 0, RVN_VFS_ERR_FORMAT},
    {0x0800, 0x0800, RVN_VFS_OK},
  };
  for (size_t i = 0; i < sizeof flag_cases / sizeof *flag_cases; ++i) {
    f = good;
    put16(f.bytes + f.local[0] + 6, flag_cases[i].local);
    put16(f.bytes + c + 8, flag_cases[i].central);
    if (flag_cases[i].expected == RVN_VFS_ERR_FORMAT) {
      CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
      continue;
    }
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    if (flag_cases[i].expected == RVN_VFS_OK)
      CHECK(read_is(&vfs, "sample", "abc"));
    else
      CHECK(read_result(&vfs, "sample", 100) == flag_cases[i].expected);
    rvn_vfs_destroy(&vfs);
  }

  const size_t format_offsets[] = {c, c + 20, c + 30, e + 12, e + 16, e + 20};
  for (size_t i = 0; i < sizeof format_offsets / sizeof *format_offsets; ++i) {
    f = good;
    f.bytes[format_offsets[i]] ^= 0x80;
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
  }
  f = good;
  --f.len;
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
  f = good;
  put32(f.bytes + c + 42, (uint32_t)c);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
  f = good;
  f.bytes[c + 47] = 0;
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_PATH));
  f = good;
  f.bytes[e + 4] = 1;
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_UNSUPPORTED));
  f = good;
  put16(f.bytes + e + 8, 0);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_UNSUPPORTED));
  f = good;
  put16(f.bytes + e + 8, UINT16_MAX);
  put16(f.bytes + e + 10, UINT16_MAX);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
  insert_zip64_locator(&f);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_UNSUPPORTED));
  f = good;
  put32(f.bytes + e + 16, UINT32_MAX);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_UNSUPPORTED));
  f = good;
  put32(f.bytes + c + 24, UINT32_MAX);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_UNSUPPORTED));
  f = good;
  put32(f.bytes + c + 42, UINT32_MAX);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_UNSUPPORTED));

  char oversized[RVN_VFS_MAX_PATH + 2];
  memset(oversized, 'x', sizeof oversized - 1);
  oversized[sizeof oversized - 1] = '\0';
  const char *names[] = {"", "/rooted", "E:\\rooted", "p/../out", "a\x7f", oversized};
  for (size_t i = 0; i < sizeof names / sizeof *names; ++i) {
    struct fixture_entry file = {names[i], "", 0, 0};
    make_zip(&f, &file, 1);
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_PATH));
  }
  const struct fixture_entry duplicate[] = {{"x/Name", "", 0, 0}, {"X\\name", "", 0, 0}};
  make_zip(&f, duplicate, 2);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_AMBIGUOUS));

  /* Local header fields and raw filename (case only). */
  const size_t corrupt_offsets[] = {0, 8, 14, 18, 22, 26, 28, 30};
  for (size_t i = 0; i < sizeof corrupt_offsets / sizeof *corrupt_offsets; ++i) {
    f = good;
    size_t off = corrupt_offsets[i];
    f.bytes[off] ^= off == 30 ? 0x20 : 0x80;
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
  }

  f = good;
  f.bytes[36] ^= 0x80;
  CHECK(save_file(zip, f.bytes, f.len));
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
  CHECK(read_result(&vfs, "sample", 100) == RVN_VFS_ERR_FORMAT);
  rvn_vfs_destroy(&vfs);

  {
    f = good;
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    f.bytes[0] ^= 0x80;
    CHECK(save_file(zip, f.bytes, f.len));
    enum rvn_vfs_err err = read_result(&vfs, "sample", 100);
    CHECK(err == RVN_VFS_ERR_IO || err == RVN_VFS_ERR_FORMAT);
    rvn_vfs_destroy(&vfs);
  }

  const size_t update_offsets[] = {0, 36, c + 46};
  for (size_t i = 0; i < sizeof update_offsets / sizeof update_offsets[0]; ++i) {
    CHECK(save_file(zip, good.bytes, good.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    int fd = open(zip, O_WRONLY);
    CHECK(fd >= 0);
    struct stat original;
    CHECK(fstat(fd, &original) == 0);
    struct timespec times[2] = {{.tv_nsec = UTIME_OMIT}};
#if defined(__APPLE__)
    times[1] = original.st_mtimespec;
#else
    times[1] = original.st_mtim;
#endif
    times[1].tv_sec += 2;
    CHECK(pwrite(fd, "x", 1, (off_t)update_offsets[i]) == 1);
    CHECK(futimens(fd, times) == 0);
    CHECK(close(fd) == 0);
    CHECK(read_result(&vfs, "sample", 100) == RVN_VFS_ERR_IO);
    rvn_vfs_destroy(&vfs);
  }

  for (unsigned variant = 0; variant < 5; ++variant) {
    f = good;
    put16(f.bytes + f.eocd + 20, 25);
    uint8_t *fake = f.bytes + f.len;
    put32(fake, 0x06054b50u);
    put16(fake + 20, 3);
    if (variant == 1)
      put16(fake + 4, 1);
    if (variant == 2) {
      put16(fake + 8, 1);
      put16(fake + 10, 1);
      put32(fake + 12, (uint32_t)f.len); /* Adjacent, but points at the LFH. */
    }
    if (variant == 3)
      put32(fake + 16, (uint32_t)f.len); /* Adjacent empty candidate. */
    if (variant == 4)
      put32(fake + 16, UINT32_MAX);
    f.len += 25;
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_is(&vfs, "sample", "abc"));
    rvn_vfs_destroy(&vfs);
  }


  for (unsigned variant = 0; variant < 3; ++variant) {
    char padding[69];
    memset(padding, 'x', sizeof padding - 1);
    padding[sizeof padding - 1] = '\0';
    const struct fixture_entry members[] = {
      {"payload", padding, 0, 0},
      {"sample", "abc", 0, 0}
    };
    make_zip(&f, members, 2);
    uint8_t *payload = f.bytes + 30 + sizeof "payload" - 1;
    memset(payload, 0, sizeof padding - 1);
    uint8_t *fake = payload + 46;
    const uint32_t fake_off = 30 + sizeof "payload" - 1 + 46;
    put32(fake, 0x06054b50u);
    put16(fake + 20, (uint16_t)(f.len - fake_off - 22));
    if (variant == 0) {
      put32(payload, 0x07064b50u);
      put32(fake + 16, UINT32_MAX);
    } else {
      put32(fake - 4, 0x02014b50u);
      put32(fake + 12, 4);
      put32(fake + 16, fake_off - 4);
      if (variant == 1) {
        put16(fake + 4, 1);
        put16(fake + 8, 1);
        put16(fake + 10, 1);
        put32(payload, 0x02014b50u);
        put32(fake + 12, 46);
        put32(fake + 16, fake_off - 46);
      }
    }
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_is(&vfs, "sample", "abc"));
    rvn_vfs_destroy(&vfs);
  }

  const enum rvn_vfs_err comment_results[] = {
    RVN_VFS_OK, RVN_VFS_ERR_FORMAT,
    RVN_VFS_ERR_UNSUPPORTED, RVN_VFS_ERR_UNSUPPORTED, RVN_VFS_OK
  };
  for (size_t i = 0; i < sizeof comment_results / sizeof *comment_results; ++i) {
    if (i == 0 || i == 4)
      make_zip(&f, NULL, 0);
    else
      f = good;
    if (i == 1)
      f.bytes[c + 20] ^= 0x80;
    if (i == 2)
      put16(f.bytes + e + 4, 1);
    if (i == 3) {
      put32(f.bytes + e + 16, UINT32_MAX);
      insert_zip64_locator(&f);
    }
    if (i == 4) {
      memmove(f.bytes + 44, f.bytes, f.len);
      memset(f.bytes, 0, 44);
      f.eocd += 44;
      f.len += 44;
      put32(f.bytes + f.eocd + 16, (uint32_t)f.eocd);
    }

    size_t comment = f.len;
    f.len += 24 + 4 * 22;
    put16(f.bytes + f.eocd + 20, (uint16_t)(f.len - comment));
    memset(f.bytes + comment, 0, f.len - comment);
    size_t fake = comment + 24;
    for (size_t off = fake; off < f.len; off += 22) {
      put32(f.bytes + off, 0x06054b50u);
      put16(f.bytes + off + 20, (uint16_t)(f.len - off - 22));
    }
    put32(f.bytes + fake + 16, (uint32_t)fake);
    put16(f.bytes + fake + 22 + 8, 1);
    put16(f.bytes + fake + 22 + 10, 1);
    put32(f.bytes + fake + 22 + 12, (uint32_t)(fake + 22));
    put16(f.bytes + fake + 44 + 4, 1);
    put32(f.bytes + fake + 66 + 16, UINT32_MAX);
    if (i == 4) {
      put32(f.bytes, 0x06054b50u);
      put16(f.bytes + 4, 1);
      put32(f.bytes + 16, 1000);
      put16(f.bytes + 20, 0);
      put32(f.bytes + 22, 0x06054b50u);
      put32(f.bytes + 22 + 16, 1000);
      put16(f.bytes + 22 + 20, 0);
    }

    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == comment_results[i]);
    if (i == 0 || i == 4) {
      struct rvn_vfs_entry_info *entries = NULL;
      size_t entry_count = 0;
      CHECK(rvn_vfs_list(&vfs, "", &entries, &entry_count) == RVN_VFS_OK);
      CHECK(entry_count == 0);
      free(entries);
      CHECK(read_result(&vfs, "sample", 100) == RVN_VFS_ERR_NOT_FOUND);
    }
    rvn_vfs_destroy(&vfs);
  }

  f = good;
  size_t locator = f.len;
  size_t fake_zip64 = locator + 20;
  size_t fake_multidisk = fake_zip64 + 22;
  f.len = fake_multidisk + 22;
  memset(f.bytes + locator, 0, f.len - locator);
  put16(f.bytes + f.eocd + 20, (uint16_t)(f.len - locator));
  put32(f.bytes + locator, 0x07064b50u);
  put32(f.bytes + fake_zip64, 0x06054b50u);
  put32(f.bytes + fake_zip64 + 16, UINT32_MAX);
  put16(f.bytes + fake_zip64 + 20, 22);
  put32(f.bytes + fake_multidisk, 0x06054b50u);
  put16(f.bytes + fake_multidisk + 4, 1);
  CHECK(save_file(zip, f.bytes, f.len));
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
  uint8_t *sample_buf = NULL;
  size_t sample_len = 0;
  CHECK(rvn_vfs_read(&vfs, "sample", 100, &sample_buf, &sample_len) == RVN_VFS_OK);
  CHECK(sample_len == 3 && memcmp(sample_buf, "abc", 3) == 0);
  free(sample_buf);
  rvn_vfs_destroy(&vfs);

  f = good;
  insert_zip64_locator(&f);
  size_t fake_empty = f.len;
  f.len += 22;
  memset(f.bytes + fake_empty, 0, 22);
  put32(f.bytes + f.eocd + 16, UINT32_MAX);
  put16(f.bytes + f.eocd + 20, 22);
  put32(f.bytes + fake_empty, 0x06054b50u);
  put32(f.bytes + fake_empty + 16, (uint32_t)fake_empty);
  CHECK(save_file(zip, f.bytes, f.len));
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_ERR_UNSUPPORTED);
  rvn_vfs_destroy(&vfs);

  const struct fixture_entry comment_entry[] = {{"comment-file", "xyz", 0, 0}};
  struct fixture inner;
  make_zip(&inner, comment_entry, 1);
  for (unsigned empty = 0; empty < 3; ++empty) {
    if (empty) {
      make_zip(&f, NULL, 0);
      if (empty == 2) {
        memmove(f.bytes + 44, f.bytes, f.len);
        memset(f.bytes, 0, 44);
        f.eocd += 44;
        f.len += 44;
        put32(f.bytes + f.eocd + 16, (uint32_t)f.eocd);
      }
    } else {
      f = good;
    }
    size_t comment_off = f.len;
    memcpy(f.bytes + comment_off, inner.bytes, inner.len);
    put16(f.bytes + f.eocd + 20, (uint16_t)inner.len);
    put32(f.bytes + comment_off + inner.central[0] + 42, (uint32_t)comment_off);
    put32(f.bytes + comment_off + inner.eocd + 16,
          (uint32_t)(comment_off + inner.central[0]));
    f.len += inner.len;
    if (empty) {
      CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
      continue;
    }
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_result(&vfs, "comment-file", 100) == RVN_VFS_ERR_NOT_FOUND);
    CHECK(read_is(&vfs, "sample", "abc"));
    rvn_vfs_destroy(&vfs);
  }

  f = good;
  size_t embedded_payload_off = c - 3;
  uint8_t embedded_payload[22] = {0};
  size_t extra = sizeof embedded_payload - 3;
  memmove(f.bytes + c + extra, f.bytes + c, f.len - c);
  f.central[0] += extra;
  f.eocd += extra;
  f.len += extra;
  put32(embedded_payload, 0x06054b50u);
  put32(embedded_payload + 16, (uint32_t)embedded_payload_off);
  put16(embedded_payload + 20,
        (uint16_t)(f.len - embedded_payload_off - sizeof embedded_payload));
  memcpy(f.bytes + embedded_payload_off, embedded_payload, sizeof embedded_payload);
  uint32_t payload_crc = UINT32_MAX;
  for (size_t i = 0; i < sizeof embedded_payload; ++i) {
    payload_crc ^= embedded_payload[i];
    for (unsigned bit = 0; bit < 8; ++bit)
      payload_crc = (payload_crc >> 1) ^ (0xedb88320u & (0u - (payload_crc & 1u)));
  }
  payload_crc ^= UINT32_MAX;
  put32(f.bytes + 14, payload_crc);
  put32(f.bytes + 18, sizeof embedded_payload);
  put32(f.bytes + 22, sizeof embedded_payload);
  put32(f.bytes + f.central[0] + 16, payload_crc);
  put32(f.bytes + f.central[0] + 20, sizeof embedded_payload);
  put32(f.bytes + f.central[0] + 24, sizeof embedded_payload);
  put32(f.bytes + f.eocd + 16, (uint32_t)f.central[0]);
  CHECK(save_file(zip, f.bytes, f.len));
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
  uint8_t *read_payload = NULL;
  size_t read_size = 0;
  CHECK(rvn_vfs_read(&vfs, "sample", sizeof embedded_payload, &read_payload,
                     &read_size) == RVN_VFS_OK);
  int payload_matches = read_size == sizeof embedded_payload &&
                        !memcmp(read_payload, embedded_payload, sizeof embedded_payload);
  free(read_payload);
  CHECK(payload_matches);
  rvn_vfs_destroy(&vfs);

  for (unsigned empty = 0; empty < 2; ++empty) {
    if (empty)
      make_zip(&f, NULL, 0);
    else
      f = good;
    size_t sig_off = f.eocd;
    memmove(f.bytes + sig_off + 10, f.bytes + sig_off, f.len - sig_off);
    put32(f.bytes + sig_off, 0x05054b50u);
    put16(f.bytes + sig_off + 4, 4);
    memcpy(f.bytes + sig_off + 6, "SIGN", 4);
    f.eocd += 10;
    f.len += 10;
    put32(f.bytes + f.eocd + 12, (uint32_t)(sig_off - (empty ? 0 : c) + 10));
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    if (empty) {
      CHECK(read_result(&vfs, "sample", 100) == RVN_VFS_ERR_NOT_FOUND);
    } else {
      CHECK(read_is(&vfs, "sample", "abc"));
    }
    rvn_vfs_destroy(&vfs);

    put16(f.bytes + sig_off + 4, 5);
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    put16(f.bytes + sig_off + 4, 4);
    memmove(f.bytes + f.eocd + 1, f.bytes + f.eocd, f.len - f.eocd);
    f.bytes[f.eocd++] = 0;
    ++f.len;
    put32(f.bytes + f.eocd + 12, (uint32_t)(sig_off - (empty ? 0 : c) + 11));
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
  }

  f = good;
  size_t rejected_cd_size = e - c;
  for (unsigned i = 0; i < 6; ++i) {
    size_t rejected_cd = f.len;
    size_t rejected_eocd = rejected_cd + rejected_cd_size;
    memcpy(f.bytes + rejected_cd, good.bytes + c, rejected_cd_size);
    put32(f.bytes + rejected_cd + 42, (uint32_t)rejected_cd);
    memcpy(f.bytes + rejected_eocd, good.bytes + e, 22);
    put32(f.bytes + rejected_eocd + 16, (uint32_t)rejected_cd);
    put16(f.bytes + rejected_eocd + 20, (uint16_t)((5 - i) * (rejected_cd_size + 22)));
    f.len = rejected_eocd + 22;
  }
  put16(f.bytes + e + 20, (uint16_t)(f.len - good.len));
  CHECK(save_file(zip, f.bytes, f.len));
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
  CHECK(read_is(&vfs, "sample", "abc"));
  rvn_vfs_destroy(&vfs);

  f = good;
  memmove(f.bytes + e + 20, f.bytes + e, 22);
  memset(f.bytes + e, 0, 20);
  put32(f.bytes + e, 0x07064b50u);
  put16(f.bytes + c + 32, 20);
  f.eocd += 20;
  f.len += 20;
  put32(f.bytes + f.eocd + 12, (uint32_t)(f.eocd - c));
  CHECK(save_file(zip, f.bytes, f.len));
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
  CHECK(read_is(&vfs, "sample", "abc"));
  rvn_vfs_destroy(&vfs);

  for (unsigned variant = 0; variant < 6; ++variant) {
    f = good;
    size_t dd_size = variant == 1 || variant == 3 ? 12 : variant >= 4 ? 16 : 0;
    memmove(f.bytes + c + dd_size, f.bytes + c, f.len - c);
    f.len += dd_size;
    put32(f.bytes + e + dd_size + 16, (uint32_t)(c + dd_size));
    put16(f.bytes + 6, variant == 1 ? 0 : 8);
    put16(f.bytes + c + dd_size + 8, variant == 0 ? 0 : 8);
    if (variant == 2 || variant >= 4)
      memset(f.bytes + 14, 0, 12);
    if (dd_size) {
      uint8_t *dd = f.bytes + c;
      if (dd_size == 16) {
        put32(dd, 0x08074b50u);
        dd += 4;
      }
      put32(dd, fixture_crc32("abc"));
      put32(dd + 4, 3);
      put32(dd + 8, variant == 5 ? 4 : 3);
    }
    if (variant != 3 && variant != 4) {
      CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
      continue;
    }
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_is(&vfs, "sample", "abc"));
    rvn_vfs_destroy(&vfs);
  }

  const struct fixture_entry noise[] = {
    {"sample", "......................", 0, 0}
  };
  make_zip(&f, noise, 1);
  size_t payload_off = 30 + strlen(noise[0].name);
  uint8_t payload[22] = {0};
  put32(payload, 0x06054b50u);
  put16(payload + 4, 1);
  put32(payload + 16, UINT32_MAX);
  put16(payload + 20, (uint16_t)(f.len - payload_off - sizeof payload));
  memcpy(f.bytes + payload_off, payload, sizeof payload);
  uint32_t crc = fixture_crc32_bytes(payload, sizeof payload);
  put32(f.bytes + 14, crc);
  put32(f.bytes + f.central[0] + 16, crc);
  CHECK(save_file(zip, f.bytes, f.len));
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
  uint8_t *buf;
  size_t len;
  CHECK(rvn_vfs_read(&vfs, "sample", sizeof payload, &buf, &len) == RVN_VFS_OK);
  int matches = len == sizeof payload && !memcmp(buf, payload, len);
  free(buf);
  CHECK(matches);
  rvn_vfs_destroy(&vfs);

  /* task-740: reject an embedded CD with a bogus LFH and look past six bad CDs. */
  enum { embedded_cd_size = 46 + sizeof "sample" - 1, embedded_eocd_size = 22,
         embedded_prefix_size = 8 };
  char padding[embedded_prefix_size + 6 * (embedded_cd_size + embedded_eocd_size) + 1];
  CHECK(e - c == embedded_cd_size);
  for (unsigned variant = 0; variant < 2; ++variant) {
    unsigned candidates = variant == 0 ? 1 : 6;
    size_t payload_size = embedded_prefix_size +
                          candidates * (embedded_cd_size + embedded_eocd_size);
    memset(padding, '.', payload_size);
    padding[payload_size] = '\0';
    const struct fixture_entry embedded = {"sample", padding, 0, 0};
    make_zip(&f, &embedded, 1);
    uint8_t expected[sizeof padding - 1];
    memcpy(expected, padding, embedded_prefix_size);
    for (unsigned i = 0; i < candidates; ++i) {
      size_t nested_off = embedded_prefix_size + i * (embedded_cd_size + embedded_eocd_size);
      size_t nested_eocd_off = payload_off + nested_off + embedded_cd_size;
      uint8_t *nested_cd = expected + nested_off;
      uint8_t *nested_eocd = nested_cd + embedded_cd_size;
      memcpy(nested_cd, good.bytes + c, embedded_cd_size);
      memcpy(nested_eocd, good.bytes + e, embedded_eocd_size);
      put32(nested_cd + 42, 1);
      if (variant == 1)
        put16(nested_cd + 30, 1);
      put32(nested_eocd + 16, (uint32_t)(payload_off + nested_off));
      put16(nested_eocd + 20, (uint16_t)(f.len - nested_eocd_off - embedded_eocd_size));
    }
    memcpy(f.bytes + payload_off, expected, payload_size);
    crc = fixture_crc32_bytes(expected, payload_size);
    put32(f.bytes + 14, crc);
    put32(f.bytes + f.central[0] + 16, crc);
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(rvn_vfs_read(&vfs, "sample", payload_size, &buf, &len) == RVN_VFS_OK);
    matches = len == payload_size && !memcmp(buf, expected, len);
    free(buf);
    CHECK(matches);
    rvn_vfs_destroy(&vfs);
  }

  for (int outer_comment = 0; outer_comment <= 1; ++outer_comment) {
    const struct fixture_entry evil = {"evil", "bad", 0, 0};
    struct fixture embedded_zip;
    make_zip(&embedded_zip, &evil, 1);
    size_t inner_base = 30 + strlen("inner.zip");
    put32(embedded_zip.bytes + embedded_zip.central[0] + 42,
          (uint32_t)(embedded_zip.local[0] + inner_base));
    put32(embedded_zip.bytes + embedded_zip.eocd + 16,
          (uint32_t)(embedded_zip.central[0] + inner_base));

    char placeholder[sizeof embedded_zip.bytes];
    memset(placeholder, 'x', embedded_zip.len);
    placeholder[embedded_zip.len] = '\0';
    const struct fixture_entry outer[] = {
      {"inner.zip", placeholder, 0, 0}, {"real", "ok", 0, 0}
    };
    make_zip(&f, outer, 2);
    if (outer_comment) {
      const struct fixture_entry comment = {"comment-file", "xyz", 0, 0};
      struct fixture inner;
      make_zip(&inner, &comment, 1);
      put32(inner.bytes + inner.central[0] + 42, (uint32_t)(inner.local[0] + f.len));
      put32(inner.bytes + inner.eocd + 16, (uint32_t)(inner.central[0] + f.len));
      put16(f.bytes + f.eocd + 20, (uint16_t)inner.len);
      memcpy(f.bytes + f.len, inner.bytes, inner.len);
      f.len += inner.len;
    }
    put16(embedded_zip.bytes + embedded_zip.eocd + 20,
          (uint16_t)(f.len - (inner_base + embedded_zip.eocd + 22)));
    memcpy(f.bytes + inner_base, embedded_zip.bytes, embedded_zip.len);
    crc = fixture_crc32_bytes(embedded_zip.bytes, embedded_zip.len);
    put32(f.bytes + 14, crc);
    put32(f.bytes + f.central[0] + 16, crc);
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_result(&vfs, "evil", 100) == RVN_VFS_ERR_NOT_FOUND);
    CHECK(read_result(&vfs, "comment-file", 100) == RVN_VFS_ERR_NOT_FOUND);
    CHECK(read_is(&vfs, "real", "ok"));
    CHECK(rvn_vfs_read(&vfs, "inner.zip", embedded_zip.len, &buf, &len) == RVN_VFS_OK);
    matches = len == embedded_zip.len && !memcmp(buf, embedded_zip.bytes, len);
    free(buf);
    CHECK(matches);
    rvn_vfs_destroy(&vfs);
  }

  for (unsigned variant = 0; variant < 3; ++variant) {
    const struct fixture_entry evil = {"evil", "bad", 0, 0};
    struct fixture embedded_zip;
    make_zip(&embedded_zip, &evil, 1);
    const char *inner_name = variant == 2 ? "../inner.zip" : "inner.zip";
    size_t inner_base = 30 + strlen(inner_name);
    put32(embedded_zip.bytes + embedded_zip.central[0] + 42,
          (uint32_t)(embedded_zip.local[0] + inner_base));
    put32(embedded_zip.bytes + embedded_zip.eocd + 16,
          (uint32_t)(embedded_zip.central[0] + inner_base));

    char placeholder[sizeof embedded_zip.bytes];
    memset(placeholder, 'x', embedded_zip.len);
    placeholder[embedded_zip.len] = '\0';
    const struct fixture_entry outer[] = {
      {inner_name, placeholder, 0, 0},
      {variant == 0 ? "../escape" : "real", "ok", 0, 0}
    };
    make_zip(&f, outer, variant == 2 ? 1 : 2);
    put16(embedded_zip.bytes + embedded_zip.eocd + 20,
          (uint16_t)(f.len - (inner_base + embedded_zip.eocd + 22)));
    memcpy(f.bytes + inner_base, embedded_zip.bytes, embedded_zip.len);
    crc = fixture_crc32_bytes(embedded_zip.bytes, embedded_zip.len);
    put32(f.bytes + f.local[0] + 14, crc);
    put32(f.bytes + f.central[0] + 16, crc);
    if (variant == 1) {
      f.bytes[f.local[1]] ^= 0x80;
      CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    } else {
      CHECK(bad_archive(zip, &f, RVN_VFS_ERR_PATH));
    }
  }

  for (int zip64 = 0; zip64 <= 1; ++zip64) {
    const struct fixture_entry evil = {"evil", "bad", 0, 0};
    struct fixture embedded_zip;
    make_zip(&embedded_zip, &evil, 1);

    char oversized_name[261];
    memset(oversized_name, 'a', sizeof oversized_name - 1);
    oversized_name[sizeof oversized_name - 1] = '\0';
    const char *inner_name = zip64 ? "inner.zip" : oversized_name;
    size_t inner_base = 30 + strlen(inner_name);
    put32(embedded_zip.bytes + embedded_zip.central[0] + 42,
          (uint32_t)(embedded_zip.local[0] + inner_base));
    put32(embedded_zip.bytes + embedded_zip.eocd + 16,
          (uint32_t)(embedded_zip.central[0] + inner_base));

    char placeholder[sizeof embedded_zip.bytes];
    memset(placeholder, 'x', embedded_zip.len);
    placeholder[embedded_zip.len] = '\0';
    const struct fixture_entry outer[] = {
      {inner_name, placeholder, 0, 0}, {"real", "ok", 0, 0}
    };
    make_zip(&f, outer, zip64 ? 2 : 1);
    if (zip64) {
      size_t cd_size = f.eocd - f.central[0];
      insert_zip64_locator(&f);
      uint8_t *z64 = f.bytes + f.eocd - 76;
      put32(z64 + 24, 2);
      put32(z64 + 32, 2);
      put32(z64 + 40, (uint32_t)cd_size);
      put32(z64 + 48, (uint32_t)f.central[0]);
      put32(f.bytes + f.eocd + 16, UINT32_MAX);
    }
    put16(embedded_zip.bytes + embedded_zip.eocd + 20,
          (uint16_t)(f.len - (inner_base + embedded_zip.eocd + 22)));
    memcpy(f.bytes + inner_base, embedded_zip.bytes, embedded_zip.len);
    crc = fixture_crc32_bytes(embedded_zip.bytes, embedded_zip.len);
    put32(f.bytes + f.local[0] + 14, crc);
    put32(f.bytes + f.central[0] + 16, crc);
    CHECK(bad_archive(zip, &f, zip64 ? RVN_VFS_ERR_UNSUPPORTED : RVN_VFS_ERR_PATH));
  }

  {
    const struct fixture_entry stub_item = {"stub-item", "xyz", 0, 0};
    const struct fixture_entry kept_item = {"kept", "ok", 0, 0};
    struct fixture disjoint, kept;
    make_zip(&disjoint, &stub_item, 1);
    make_zip(&kept, &kept_item, 1);
    size_t disjoint_local_len = disjoint.central[0];
    size_t disjoint_cd_len = disjoint.eocd - disjoint.central[0];
    put32(kept.bytes + kept.central[0] + 42,
          (uint32_t)(kept.local[0] + disjoint_local_len));
    put32(kept.bytes + kept.eocd + 16,
          (uint32_t)(kept.central[0] + disjoint_local_len));

    memcpy(f.bytes, disjoint.bytes, disjoint_local_len);
    memcpy(f.bytes + disjoint_local_len, kept.bytes, kept.len);
    size_t trial_cd = disjoint_local_len + kept.len;
    size_t trial_eocd = trial_cd + disjoint_cd_len;
    memcpy(f.bytes + trial_cd, disjoint.bytes + disjoint.central[0], disjoint_cd_len);
    memcpy(f.bytes + trial_eocd, disjoint.bytes + disjoint.eocd, 22);
    put32(f.bytes + trial_eocd + 16, (uint32_t)trial_cd);
    f.len = trial_eocd + 22;
    put16(f.bytes + disjoint_local_len + kept.eocd + 20,
          (uint16_t)(f.len - (disjoint_local_len + kept.len)));
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_is(&vfs, "kept", "ok"));
    CHECK(read_result(&vfs, "stub-item", 100) == RVN_VFS_ERR_NOT_FOUND);
    rvn_vfs_destroy(&vfs);
  }

  for (unsigned count = 1; count <= 2; ++count) {
    const struct fixture_entry evil = {"evil", "bad", 0, 0};
    struct fixture embedded_zip;
    make_zip(&embedded_zip, &evil, 1);
    size_t inner_base = 30 + strlen("inner.zip");
    put32(embedded_zip.bytes + embedded_zip.central[0] + 42,
          (uint32_t)(embedded_zip.local[0] + inner_base));
    put32(embedded_zip.bytes + embedded_zip.eocd + 16,
          (uint32_t)(embedded_zip.central[0] + inner_base));

    char placeholder[sizeof embedded_zip.bytes];
    memset(placeholder, 'x', embedded_zip.len);
    placeholder[embedded_zip.len] = '\0';
    const struct fixture_entry outer[] = {
      {"inner.zip", placeholder, 0, 0}, {"real", "ok", 0, 0}
    };
    make_zip(&f, outer, count);
    put16(embedded_zip.bytes + embedded_zip.eocd + 20,
          (uint16_t)(f.len - (inner_base + embedded_zip.eocd + 22)));
    memcpy(f.bytes + inner_base, embedded_zip.bytes, embedded_zip.len);
    crc = fixture_crc32_bytes(embedded_zip.bytes, embedded_zip.len);
    put32(f.bytes + f.local[0] + 14, crc);
    put32(f.bytes + f.central[0] + 16, crc);
    f.bytes[f.local[0]] ^= 0x80;
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    f.bytes[f.local[0]] ^= 0x80;

    put16(f.bytes + f.local[0] + 26, UINT16_MAX);
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    put16(f.bytes + f.local[0] + 26, (uint16_t)strlen("inner.zip"));

    put16(f.bytes + f.local[0] + 28, UINT16_MAX);
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    put16(f.bytes + f.local[0] + 28, 0);

    f.bytes[f.central[0]] ^= 0x80;
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    f.bytes[f.central[0]] ^= 0x80;

    put32(f.bytes + f.central[0] + 20, UINT32_MAX - 1u);
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    put32(f.bytes + f.central[0] + 20, (uint32_t)embedded_zip.len);

    put32(f.bytes + f.central[0] + 20, 0);
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    put32(f.bytes + f.central[0] + 20, (uint32_t)embedded_zip.len);

    put16(f.bytes + f.eocd + 10, 0);
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    put16(f.bytes + f.eocd + 10, (uint16_t)count);

    const uint16_t inflated = (uint16_t)(count + 1);
    put16(f.bytes + f.eocd + 8, inflated);
    put16(f.bytes + f.eocd + 10, inflated);
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    put16(f.bytes + f.eocd + 8, (uint16_t)count);
    put16(f.bytes + f.eocd + 10, (uint16_t)count);

    put16(f.bytes + f.eocd + 8, UINT16_MAX);
    put16(f.bytes + f.eocd + 10, UINT16_MAX);
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    put16(f.bytes + f.eocd + 8, (uint16_t)count);
    put16(f.bytes + f.eocd + 10, (uint16_t)count);

    put16(f.bytes + f.eocd + 10, inflated);
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    put16(f.bytes + f.eocd + 10, (uint16_t)count);
  }

  {
    const struct fixture_entry child = {"child", "bad", 0, 0};
    struct fixture child_zip;
    make_zip(&child_zip, &child, 1);
    char placeholder[sizeof child_zip.bytes];
    memset(placeholder, 'x', child_zip.len);
    placeholder[child_zip.len] = '\0';
    const struct fixture_entry outer[] = {
      {"first", "ok", 0, 0}, {"nested.zip", placeholder, 0, 0}
    };

    for (uint16_t count = 1; count <= 2; ++count) {
      size_t nested = count - 1;
      make_zip(&f, outer + (2 - count), count);
      size_t inner_base = f.local[nested] + 30 + strlen("nested.zip");
      put32(child_zip.bytes + child_zip.central[0] + 42,
            (uint32_t)(child_zip.local[0] + inner_base));
      put32(child_zip.bytes + child_zip.eocd + 16,
            (uint32_t)(child_zip.central[0] + inner_base));
      put16(child_zip.bytes + child_zip.eocd + 20,
            (uint16_t)(f.len - (inner_base + child_zip.eocd + 22)));
      memcpy(f.bytes + inner_base, child_zip.bytes, child_zip.len);
      crc = fixture_crc32_bytes(child_zip.bytes, child_zip.len);
      put32(f.bytes + f.local[nested] + 14, crc);
      put32(f.bytes + f.central[nested] + 16, crc);

      if (count == 1) {
        f.bytes[f.local[0]] ^= 0x80;
        CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
        f.bytes[f.local[0]] ^= 0x80;
        put32(f.bytes + f.eocd + 16, 0);
        CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
        CHECK(save_file(zip, f.bytes, f.len));
        enum rvn_vfs_err err = rvn_vfs_mount_zip(&vfs, zip);
        enum rvn_vfs_err child_err = read_result(&vfs, "child", 100);
        rvn_vfs_destroy(&vfs);
        CHECK(err == RVN_VFS_ERR_FORMAT && child_err == RVN_VFS_ERR_NOT_FOUND);

        put32(f.bytes + f.eocd + 16, (uint32_t)f.central[0]);
        put32(f.bytes + f.eocd + 16, (uint32_t)f.eocd);
        CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
        put32(f.bytes + f.eocd + 16, (uint32_t)f.central[0]);
        put32(f.bytes + f.eocd + 16, (uint32_t)f.central[0] + 1);
        CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
        put32(f.bytes + f.eocd + 16, (uint32_t)f.central[0]);
        put32(f.bytes + f.eocd + 12, (uint32_t)f.len + 100);
        CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
        put32(f.bytes + f.eocd + 12, (uint32_t)(f.eocd - f.central[0]));

        const uint32_t cd_bytes = (uint32_t)(f.eocd - f.central[0]);
        const struct {
          uint16_t count;
          uint32_t bytes;
        } cases[] = {{1, 0}, {1, 10}, {1, 46}, {1, cd_bytes + 4}, {0, 0}};
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
          put16(f.bytes + f.eocd + 8, cases[i].count);
          put16(f.bytes + f.eocd + 10, cases[i].count);
          put32(f.bytes + f.eocd + 12, cases[i].bytes);
          CHECK(save_file(zip, f.bytes, f.len));
          err = rvn_vfs_mount_zip(&vfs, zip);
          child_err = read_result(&vfs, "child", 100);
          rvn_vfs_destroy(&vfs);
          CHECK(err == RVN_VFS_ERR_FORMAT && child_err == RVN_VFS_ERR_NOT_FOUND);
        }
        put16(f.bytes + f.eocd + 8, 1);
        put16(f.bytes + f.eocd + 10, 1);
        put32(f.bytes + f.eocd + 12, cd_bytes);
      } else {
        put16(f.bytes + f.eocd + 8, 1);
        put16(f.bytes + f.eocd + 10, 1);
        CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
        put16(f.bytes + f.eocd + 8, 2);
        CHECK(bad_archive(zip, &f, RVN_VFS_ERR_UNSUPPORTED));
      }
    }

    const struct fixture_entry outer2[] = {
      {"nested.zip", placeholder, 0, 0}, {"other.txt", "b", 0, 0}
    };
    make_zip(&f, outer2, 2);
    size_t inner_base = f.local[0] + 30 + strlen(outer2[0].name);
    put32(child_zip.bytes + child_zip.central[0] + 42,
          (uint32_t)(child_zip.local[0] + inner_base));
    put32(child_zip.bytes + child_zip.eocd + 16,
          (uint32_t)(child_zip.central[0] + inner_base));
    put16(child_zip.bytes + child_zip.eocd + 20,
          (uint16_t)(f.len - (inner_base + child_zip.eocd + 22)));
    memcpy(f.bytes + inner_base, child_zip.bytes, child_zip.len);
    crc = fixture_crc32_bytes(child_zip.bytes, child_zip.len);
    put32(f.bytes + f.local[0] + 14, crc);
    put32(f.bytes + f.central[0] + 16, crc);
    put32(f.bytes + f.eocd + 12, (uint32_t)(f.eocd - f.central[1]));
    for (uint16_t count = 2; count > 0; --count) {
      put16(f.bytes + f.eocd + 8, count);
      put16(f.bytes + f.eocd + 10, count);
      CHECK(save_file(zip, f.bytes, f.len));
      enum rvn_vfs_err err = rvn_vfs_mount_zip(&vfs, zip);
      enum rvn_vfs_err child_err = read_result(&vfs, "child", 100);
      rvn_vfs_destroy(&vfs);
      CHECK(err == RVN_VFS_ERR_FORMAT && child_err == RVN_VFS_ERR_NOT_FOUND);
    }
  }

  {
    const struct fixture_entry child = {"child", "ok", 0, 0};
    struct fixture child_zip;
    make_zip(&child_zip, &child, 1);
    for (size_t prefix_len = 0; prefix_len <= 32; prefix_len += 32) {
      make_zip(&f, NULL, 0);
      size_t child_off = prefix_len + 6;
      f.eocd = child_off + child_zip.len;
      memmove(f.bytes + f.eocd, f.bytes, f.len);
      f.len += f.eocd;
      memset(f.bytes, 'x', prefix_len);
      put32(f.bytes + prefix_len, 0x05054b50u);
      put16(f.bytes + prefix_len + 4, (uint16_t)child_zip.len);
      put16(child_zip.bytes + child_zip.eocd + 20,
            (uint16_t)(f.len - (child_off + child_zip.len)));
      memcpy(f.bytes + child_off, child_zip.bytes, child_zip.len);
      put32(f.bytes + f.eocd + 12, (uint32_t)(6 + child_zip.len));
      CHECK(save_file(zip, f.bytes, f.len));
      CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
      CHECK(list_is(&vfs, "", NULL, 0));
      CHECK(read_result(&vfs, "child", 100) == RVN_VFS_ERR_NOT_FOUND);
      rvn_vfs_destroy(&vfs);

      put16(f.bytes + prefix_len + 4, (uint16_t)(child_zip.len - 1));
      CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));

      put16(f.bytes + prefix_len + 4, (uint16_t)child_zip.len);
      put32(f.bytes + f.eocd + 12, 0);
      put32(f.bytes + f.eocd + 16, (uint32_t)prefix_len);
      CHECK(save_file(zip, f.bytes, f.len));
      enum rvn_vfs_err err = rvn_vfs_mount_zip(&vfs, zip);
      enum rvn_vfs_err child_err = read_result(&vfs, "child", 100);
      rvn_vfs_destroy(&vfs);
      CHECK(err == RVN_VFS_ERR_FORMAT && child_err == RVN_VFS_ERR_NOT_FOUND);
    }
  }

  {
    char placeholder[121];
    memset(placeholder, 'x', 120);
    placeholder[120] = '\0';
    const struct fixture_entry wrapper = {"wrapper", placeholder, 0, 0};
    const struct fixture_entry kept_item = {"kept", "ok", 0, 0};
    struct fixture kept;
    make_zip(&kept, &kept_item, 1);
    make_zip(&f, &wrapper, 1);
    memmove(f.bytes + 57, f.bytes + 37, f.len - 37);
    memset(f.bytes + 37, 0, 20);
    put16(f.bytes + 28, 20);
    f.central[0] += 20;
    f.eocd += 20;
    f.len += 20;
    put32(f.bytes + f.eocd + 16, (uint32_t)f.central[0]);

    put32(kept.bytes + kept.central[0] + 42, (uint32_t)(kept.local[0] + 45));
    put32(kept.bytes + kept.eocd + 16, (uint32_t)(kept.central[0] + 45));
    put16(kept.bytes + kept.eocd + 20, (uint16_t)(f.len - (45 + kept.eocd + 22)));
    memcpy(f.bytes + 45, kept.bytes, kept.len);
    crc = fixture_crc32_bytes(f.bytes + 57, 120);
    put32(f.bytes + 14, crc);
    put32(f.bytes + f.central[0] + 16, crc);
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_result(&vfs, "kept", 100) == RVN_VFS_ERR_NOT_FOUND);
    uint8_t *wbuf = NULL;
    size_t wlen = 0;
    CHECK(rvn_vfs_read(&vfs, "wrapper", 120, &wbuf, &wlen) == RVN_VFS_OK &&
          wlen == 120 && !memcmp(wbuf, f.bytes + 57, 120));
    free(wbuf);
    rvn_vfs_destroy(&vfs);
  }

  {
    const struct fixture_entry wrapper = {"wrapper", "ok", 0, 0};
    const struct fixture_entry kept_item = {"kept", "ok", 0, 0};
    struct fixture kept;
    make_zip(&kept, &kept_item, 1);
    make_zip(&f, &wrapper, 1);
    CHECK(kept.len == 108);
    size_t cd_meta = f.eocd;
    size_t kept_base = cd_meta + 8;
    memmove(f.bytes + cd_meta + 120, f.bytes + cd_meta, f.len - cd_meta);
    memset(f.bytes + cd_meta, 0, 120);
    f.eocd += 120;
    f.len += 120;
    put16(f.bytes + f.central[0] + 30, 20);
    put16(f.bytes + f.central[0] + 32, 100);
    put32(f.bytes + f.eocd + 12, (uint32_t)(f.eocd - f.central[0]));

    put32(kept.bytes + kept.central[0] + 42, (uint32_t)(kept_base + kept.local[0]));
    put32(kept.bytes + kept.eocd + 16, (uint32_t)(kept_base + kept.central[0]));
    put16(kept.bytes + kept.eocd + 20, (uint16_t)(f.len - (kept_base + kept.len)));
    memcpy(f.bytes + kept_base, kept.bytes, kept.len);
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_is(&vfs, "wrapper", "ok"));
    CHECK(read_result(&vfs, "kept", 100) == RVN_VFS_ERR_NOT_FOUND);
    rvn_vfs_destroy(&vfs);
  }

  {
    const struct fixture_entry outer[] = {
      {"wrap0", "a", 0, 0}, {"wrap1", "b", 0, 0}
    };
    const size_t cd1_len = 46 + strlen(outer[1].name);
    char placeholder[52];
    CHECK(cd1_len == sizeof placeholder - 1);
    memset(placeholder, 'x', cd1_len);
    placeholder[cd1_len] = '\0';
    const struct fixture_entry kept_item = {"kept", placeholder, 0, 0};
    struct fixture kept;
    make_zip(&kept, &kept_item, 1);
    CHECK(kept.local[0] == 0 && kept.central[0] == 85);
    CHECK(kept.eocd == 135 && kept.len == 157);
    make_zip(&f, outer, 2);

    const size_t comment0_len = 40, comment1_len = 80;
    size_t comment0_off = f.central[1];
    size_t cd1_off = comment0_off + comment0_len;
    size_t comment1_off = cd1_off + cd1_len;
    size_t kept_base = cd1_off - 34;
    size_t kept_end = kept_base + kept.eocd + 22;
    CHECK(f.eocd - comment0_off == cd1_len);
    CHECK(f.len + comment0_len + comment1_len <= sizeof f.bytes);
    memmove(f.bytes + comment1_off + comment1_len, f.bytes + f.eocd, f.len - f.eocd);
    memmove(f.bytes + cd1_off, f.bytes + comment0_off, cd1_len);
    memset(f.bytes + comment0_off, 0, comment0_len);
    memset(f.bytes + comment1_off, 0, comment1_len);
    f.central[1] = cd1_off;
    f.eocd += comment0_len + comment1_len;
    f.len += comment0_len + comment1_len;
    put16(f.bytes + f.central[0] + 32, (uint16_t)comment0_len);
    put16(f.bytes + f.central[1] + 32, (uint16_t)comment1_len);
    put32(f.bytes + f.eocd + 12, (uint32_t)(f.eocd - f.central[0]));

    CHECK(comment0_off < kept_base && kept_base + 34 == cd1_off);
    CHECK(kept_base + kept.central[0] == comment1_off);
    CHECK(kept_end == comment1_off + 72 && kept_end < comment1_off + comment1_len);
    crc = fixture_crc32_bytes(f.bytes + cd1_off, cd1_len);
    put32(kept.bytes + kept.local[0] + 14, crc);
    put32(kept.bytes + kept.central[0] + 16, crc);
    put32(kept.bytes + kept.central[0] + 42, (uint32_t)kept_base);
    put32(kept.bytes + kept.eocd + 16, (uint32_t)comment1_off);
    put16(kept.bytes + kept.eocd + 20, (uint16_t)(f.len - kept_end));
    memcpy(f.bytes + kept_base, kept.bytes, 34);
    memcpy(f.bytes + comment1_off, kept.bytes + kept.central[0], 72);
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_is(&vfs, "wrap0", "a"));
    CHECK(read_is(&vfs, "wrap1", "b"));
    CHECK(read_result(&vfs, "kept", 100) == RVN_VFS_ERR_NOT_FOUND);
    rvn_vfs_destroy(&vfs);

    f.bytes[f.local[0]] ^= 0x80;
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    f.bytes[f.local[0]] ^= 0x80;
    f.bytes[f.local[1]] ^= 0x80;
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    f.bytes[f.local[1]] ^= 0x80;
  }

  {
    enum { payload_len = 106, descriptor_len = 16 };
    char placeholder[payload_len + 1];
    memset(placeholder, 'x', payload_len);
    placeholder[payload_len] = '\0';
    const struct fixture_entry outer = {"ddwrap", placeholder, 0, 0x0008};
    const struct fixture_entry kept_item = {"kept", "ok", 0, 0};
    struct fixture kept;
    make_zip(&kept, &kept_item, 1);
    CHECK(kept.len == payload_len + 2 && kept.eocd + 20 == payload_len);
    make_zip(&f, &outer, 1);

    size_t dd_off = f.central[0];
    size_t data_off = dd_off - payload_len;
    size_t cd_off = dd_off + descriptor_len;
    size_t eocd_off = f.eocd + descriptor_len;
    size_t comment_off = eocd_off + 22;
    /* The first two descriptor signature bytes also encode kept's comment length. */
    size_t total_len = dd_off + 2 + 0x4b50u;
    CHECK(comment_off <= total_len && total_len - comment_off <= UINT16_MAX);
    uint8_t *buf = calloc(1, total_len);
    CHECK(buf);
    memcpy(buf, f.bytes, dd_off);
    memcpy(buf + cd_off, f.bytes + dd_off, f.len - dd_off);
    put32(kept.bytes + kept.central[0] + 42, (uint32_t)(data_off + kept.local[0]));
    put32(kept.bytes + kept.eocd + 16, (uint32_t)(data_off + kept.central[0]));
    memcpy(buf + data_off, kept.bytes, payload_len);
    crc = fixture_crc32_bytes(buf + data_off, payload_len);
    memset(buf + f.local[0] + 14, 0, 12);
    put32(buf + dd_off, 0x08074b50u);
    put32(buf + dd_off + 4, crc);
    put32(buf + dd_off + 8, payload_len);
    put32(buf + dd_off + 12, payload_len);
    put32(buf + cd_off + 16, crc);
    put32(buf + eocd_off + 16, (uint32_t)cd_off);
    put16(buf + eocd_off + 20, (uint16_t)(total_len - comment_off));

    int mounted = save_file(zip, buf, total_len) &&
                  rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK;
    int kept_hidden = mounted && read_result(&vfs, "kept", 100) == RVN_VFS_ERR_NOT_FOUND;
    uint8_t *data = NULL;
    size_t len = 0;
    int matches = mounted &&
                  rvn_vfs_read(&vfs, "ddwrap", payload_len, &data, &len) == RVN_VFS_OK &&
                  len == payload_len && !memcmp(data, kept.bytes, payload_len);
    free(data);
    rvn_vfs_destroy(&vfs);
    buf[0] ^= 0x80;
    int saved_corrupt = save_file(zip, buf, total_len);
    free(buf);
    CHECK(mounted);
    CHECK(kept_hidden);
    CHECK(matches);
    CHECK(saved_corrupt);
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_ERR_FORMAT);
    CHECK(vfs.mount_count == 0);
    rvn_vfs_destroy(&vfs);
  }

  {
    enum { part0_len = 34, part1_len = 80 };
    char part0_placeholder[part0_len + 1], part1_placeholder[part1_len + 1];
    memset(part0_placeholder, 'x', part0_len);
    part0_placeholder[part0_len] = '\0';
    memset(part1_placeholder, 'x', part1_len);
    part1_placeholder[part1_len] = '\0';
    const struct fixture_entry outer[] = {
      {"part0", part0_placeholder, 0, 0}, {"part1", part1_placeholder, 0, 0}
    };
    const size_t part1_header_len = 30 + strlen(outer[1].name);
    char kept_placeholder[36];
    CHECK(part1_header_len == sizeof kept_placeholder - 1);
    memset(kept_placeholder, 'x', part1_header_len);
    kept_placeholder[part1_header_len] = '\0';
    const struct fixture_entry kept_item = {"kept", kept_placeholder, 0, 0};
    struct fixture kept;
    make_zip(&kept, &kept_item, 1);
    CHECK(kept.local[0] == 0 && kept.central[0] == 34 + 35);
    CHECK(kept.eocd == 119 && kept.len == 141);
    make_zip(&f, outer, 2);

    size_t part0_data = f.local[0] + 30 + strlen(outer[0].name);
    size_t part1_data = f.local[1] + part1_header_len;
    size_t kept_end = part0_data + kept.eocd + 22;
    CHECK(part0_data + part0_len == f.local[1]);
    CHECK(part0_data + kept.central[0] == part1_data);
    CHECK(kept_end == part1_data + 72 && kept_end < f.central[0]);
    CHECK(part1_data + part1_len == f.central[0]);

    /* Appending the little-endian CRC32 fixes part1's CRC at this value,
       so its local header is final before it is checksummed as kept's payload. */
    const uint32_t part1_crc = 0x2144df1cu;
    put32(f.bytes + f.local[1] + 14, part1_crc);
    uint32_t kept_crc = fixture_crc32_bytes(f.bytes + f.local[1], part1_header_len);
    put32(kept.bytes + kept.local[0] + 14, kept_crc);
    put32(kept.bytes + kept.central[0] + 16, kept_crc);
    put32(kept.bytes + kept.central[0] + 42, (uint32_t)part0_data);
    put32(kept.bytes + kept.eocd + 16, (uint32_t)part1_data);
    put16(kept.bytes + kept.eocd + 20, (uint16_t)(f.len - kept_end));
    memcpy(f.bytes + part0_data, kept.bytes, 34);
    memcpy(f.bytes + part1_data, kept.bytes + kept.central[0], 72);
    put32(f.bytes + part1_data + part1_len - 4,
          fixture_crc32_bytes(f.bytes + part1_data, part1_len - 4));

    crc = fixture_crc32_bytes(f.bytes + part0_data, part0_len);
    put32(f.bytes + f.local[0] + 14, crc);
    put32(f.bytes + f.central[0] + 16, crc);
    crc = fixture_crc32_bytes(f.bytes + part1_data, part1_len);
    CHECK(crc == part1_crc);
    put32(f.bytes + f.local[1] + 14, crc);
    put32(f.bytes + f.central[1] + 16, crc);
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    const size_t data_off[] = {part0_data, part1_data};
    const size_t data_len[] = {part0_len, part1_len};
    for (size_t i = 0; i < 2; ++i) {
      uint8_t *data;
      size_t len;
      CHECK(rvn_vfs_read(&vfs, outer[i].name, data_len[i], &data, &len) == RVN_VFS_OK);
      int matches = len == data_len[i] && !memcmp(data, f.bytes + data_off[i], len);
      free(data);
      CHECK(matches);
    }
    CHECK(read_result(&vfs, "kept", 100) == RVN_VFS_ERR_NOT_FOUND);
    rvn_vfs_destroy(&vfs);

    f.bytes[f.local[1]] ^= 0x80;
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
    f.bytes[f.local[1]] ^= 0x80;
  }

  const size_t relative_stubs[] = {80, 70000};
  for (size_t i = 0; i < sizeof relative_stubs / sizeof relative_stubs[0]; ++i) {
    size_t stub_len = relative_stubs[i];
    uint8_t *bytes = malloc(stub_len + good.len);
    CHECK(bytes);
    memset(bytes, 'x', stub_len);
    memcpy(bytes + stub_len, good.bytes, good.len);
    int saved = save_file(zip, bytes, stub_len + good.len);
    free(bytes);
    CHECK(saved);
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    int matches = read_is(&vfs, "sample", "abc");
    rvn_vfs_destroy(&vfs);
    CHECK(matches);
  }

  for (int variant = 0; variant < 2; ++variant) {
    const size_t stub_len = 80;
    f = good;
    memmove(f.bytes + stub_len, f.bytes, f.len);
    memset(f.bytes, 'x', stub_len);
    f.local[0] += stub_len;
    f.central[0] += stub_len;
    f.eocd += stub_len;
    f.len += stub_len;
    put32(f.bytes + f.central[0] + 42, (uint32_t)stub_len);
    put32(f.bytes + f.eocd + 16, (uint32_t)f.central[0]);

    size_t fake_eocd = variant ? 47 : 10;
    if (variant) {
      memset(f.bytes, 0, 47);
      put32(f.bytes, 0x02014b50u);
      put32(f.bytes + 20, 3);
      put32(f.bytes + 24, 3);
      put16(f.bytes + 28, 1);
      f.bytes[46] = 'a';
    }
    uint8_t *fake = f.bytes + fake_eocd;
    memset(fake, 0, 22);
    put32(fake, 0x06054b50u);
    put16(fake + 8, 1);
    put16(fake + 10, 1);
    put32(fake + 12, (uint32_t)fake_eocd);
    put16(fake + 20, (uint16_t)(f.len - fake_eocd - 22));

    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_is(&vfs, "sample", "abc"));
    rvn_vfs_destroy(&vfs);
  }

  {
    f = good;
    insert_zip64_locator(&f);
    uint8_t *z64 = f.bytes + f.eocd - 76;
    put32(z64 + 24, 1);
    put32(z64 + 32, 1);
    put32(z64 + 40, (uint32_t)(e - c));
    put32(z64 + 48, (uint32_t)c);
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_UNSUPPORTED));
  }

  {
    const struct fixture_entry evil = {"evil", "bad", 0, 0};
    struct fixture embedded_zip;
    make_zip(&embedded_zip, &evil, 1);
    size_t inner_base = 30 + strlen("inner.zip");
    put32(embedded_zip.bytes + embedded_zip.central[0] + 42,
          (uint32_t)(embedded_zip.local[0] + inner_base));
    put32(embedded_zip.bytes + embedded_zip.eocd + 16,
          (uint32_t)(embedded_zip.central[0] + inner_base));

    char placeholder[sizeof embedded_zip.bytes];
    memset(placeholder, 'x', embedded_zip.len);
    placeholder[embedded_zip.len] = '\0';
    const struct fixture_entry outer[] = {
      {"inner.zip", placeholder, 0, 0}, {"real", "ok", 0, 0}
    };
    make_zip(&f, outer, 2);
    size_t cd_size = f.eocd - f.central[0];
    insert_zip64_locator(&f);
    uint8_t *z64 = f.bytes + f.eocd - 76;
    put32(z64 + 24, 2);
    put32(z64 + 32, 2);
    put32(z64 + 40, (uint32_t)cd_size);
    put32(z64 + 48, (uint32_t)f.central[0]);
    put16(embedded_zip.bytes + embedded_zip.eocd + 20,
          (uint16_t)(f.len - (inner_base + embedded_zip.eocd + 22)));
    memcpy(f.bytes + inner_base, embedded_zip.bytes, embedded_zip.len);
    crc = fixture_crc32_bytes(embedded_zip.bytes, embedded_zip.len);
    put32(f.bytes + f.local[0] + 14, crc);
    put32(f.bytes + f.central[0] + 16, crc);
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_UNSUPPORTED));
  }

  {
    const struct fixture_entry child = {"child", "ok", 0, 0};
    struct fixture child_zip, outer_zip;
    make_zip(&child_zip, &child, 1);
    char placeholder[sizeof child_zip.bytes];
    memset(placeholder, 'x', child_zip.len);
    placeholder[child_zip.len] = '\0';
    const struct fixture_entry outer = {"nested.zip", placeholder, 0, 0};
    make_zip(&outer_zip, &outer, 1);

    size_t child_off = 30 + strlen(outer.name);
    put32(child_zip.bytes + child_zip.central[0] + 42,
          (uint32_t)(child_off + child_zip.local[0]));
    put32(child_zip.bytes + child_zip.eocd + 16,
          (uint32_t)(child_off + child_zip.central[0]));
    /* Make the embedded EOCD eligible for the scan through EOF. */
    put16(child_zip.bytes + child_zip.eocd + 20,
          (uint16_t)(outer_zip.len - child_off - child_zip.len));
    memcpy(outer_zip.bytes + child_off, child_zip.bytes, child_zip.len);
    crc = fixture_crc32_bytes(child_zip.bytes, child_zip.len);
    put32(outer_zip.bytes + outer_zip.local[0] + 14, crc);
    put32(outer_zip.bytes + outer_zip.central[0] + 16, crc);

    for (unsigned variant = 1; variant <= 3; ++variant) {
      f = outer_zip;
      if (variant & 1u)
        put32(f.bytes + f.eocd + 16, UINT32_MAX);
      if (variant & 2u)
        put32(f.bytes + f.eocd + 12, UINT32_MAX);
      CHECK(bad_archive(zip, &f, RVN_VFS_ERR_UNSUPPORTED));
    }
  }

  {
    const size_t prefix_len = 64;
    const struct fixture_entry child = {"child", "ok", 0, 0};
    struct fixture child_zip;
    make_zip(&child_zip, &child, 1);
    char placeholder[sizeof child_zip.bytes];
    memset(placeholder, 'x', child_zip.len);
    placeholder[child_zip.len] = '\0';
    const struct fixture_entry wrapper = {"nested.zip", placeholder, 0, 0};

    for (size_t ext_len = 64; ext_len <= 128; ext_len += 64) {
      make_zip(&f, ext_len == 64 ? &wrapper : &child, 1);
      size_t z64_off = f.eocd;
      size_t ext_off = z64_off + 56;
      size_t cd_size = z64_off - f.central[0];
      insert_zip64_locator(&f);
      memmove(f.bytes + ext_off + ext_len, f.bytes + ext_off, f.len - ext_off);
      memset(f.bytes + ext_off, 0, ext_len);
      f.len += ext_len;
      uint8_t *z64 = f.bytes + z64_off;
      put32(z64 + 4, (uint32_t)(44 + ext_len));
      put32(z64 + 24, 1);
      put32(z64 + 32, 1);
      put32(z64 + 40, (uint32_t)cd_size);
      put32(z64 + 48, (uint32_t)f.central[0]);

      memmove(f.bytes + prefix_len, f.bytes, f.len);
      memset(f.bytes, 'x', prefix_len);
      f.len += prefix_len;
      f.eocd += ext_len + prefix_len;
      size_t child_off = prefix_len + (ext_len == 64 ? 30 + strlen(wrapper.name) : ext_off);
      put16(child_zip.bytes + child_zip.eocd + 20,
            (uint16_t)(f.len - (child_off + child_zip.len)));
      memcpy(f.bytes + child_off, child_zip.bytes, child_zip.len);
      if (ext_len == 64) {
        crc = fixture_crc32_bytes(child_zip.bytes, child_zip.len);
        put32(f.bytes + prefix_len + f.local[0] + 14, crc);
        put32(f.bytes + prefix_len + f.central[0] + 16, crc);
      }
      CHECK(bad_archive(zip, &f, RVN_VFS_ERR_UNSUPPORTED));
    }
  }

  /* A fake multidisk directory can appear inside a local-header extra field. */
  f = good;
  memmove(f.bytes + 36 + 68, f.bytes + 36, f.len - 36);
  memset(f.bytes + 36, 0, 68);
  put16(f.bytes + 28, 68);
  f.central[0] += 68;
  f.eocd += 68;
  f.len += 68;
  put32(f.bytes + f.eocd + 16, (uint32_t)f.central[0]);

  put32(f.bytes + 36, 0x02014b50u);
  put32(f.bytes + 82, 0x06054b50u);
  put16(f.bytes + 82 + 4, 1);
  put16(f.bytes + 82 + 8, 1);
  put16(f.bytes + 82 + 10, 1);
  put32(f.bytes + 82 + 12, 46);
  put32(f.bytes + 82 + 16, 36);
  put16(f.bytes + 82 + 20, (uint16_t)(f.len - (82 + 22)));
  CHECK(save_file(zip, f.bytes, f.len));
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
  CHECK(read_is(&vfs, "sample", "abc"));
  rvn_vfs_destroy(&vfs);

  {
    enum { padding_len = 1152 * 1024, dummy_pairs = 1050, locator_size = 20 };
    uint8_t padding[4096];
    memset(padding, 'x', sizeof padding);

    /* Each locator can spend 256 probe steps before reaching byte zero. */
    uint8_t pair[locator_size + 22] = {0};
    put32(pair, 0x07064b50u);
    put32(pair + 16, 1);
    uint8_t *eocd = pair + locator_size;
    put32(eocd, 0x06054b50u);
    memset(eocd + 4, 0xff, 16);

    const struct fixture_entry child = {"child", "ok", 0, 0};
    struct fixture child_zip;
    make_zip(&child_zip, &child, 1);
    char placeholder[sizeof child_zip.bytes];
    memset(placeholder, 'x', child_zip.len);
    placeholder[child_zip.len] = '\0';
    const struct fixture_entry outer = {"nested.zip", placeholder, 0, 0};
    const enum rvn_vfs_err expected[] = {
      RVN_VFS_OK, RVN_VFS_ERR_UNSUPPORTED, RVN_VFS_ERR_FORMAT
    };
    for (size_t variant = 0; variant < sizeof expected / sizeof expected[0]; ++variant) {
      f = good;
      if (expected[variant] != RVN_VFS_OK) {
        make_zip(&f, &outer, 1);
        if (expected[variant] == RVN_VFS_ERR_UNSUPPORTED) {
          size_t z64_off = f.eocd;
          insert_zip64_locator(&f);
          uint8_t *z64 = f.bytes + z64_off;
          put16(z64 + 12, 45);
          put16(z64 + 14, 45);
          put32(z64 + 24, 1);
          put32(z64 + 32, 1);
          put32(z64 + 40, (uint32_t)(z64_off - f.central[0]));
          put32(z64 + 48, (uint32_t)f.central[0]);
          memset(f.bytes + f.eocd + 8, 0xff, 12);
        } else {
          f.bytes[f.local[0]] ^= 0x80;
        }
        size_t child_off = f.local[0] + 30 + strlen(outer.name);
        put16(child_zip.bytes + child_zip.eocd + 20,
              (uint16_t)(f.len - child_off - child_zip.len));
        memcpy(f.bytes + child_off, child_zip.bytes, child_zip.len);
        crc = fixture_crc32_bytes(child_zip.bytes, child_zip.len);
        put32(f.bytes + f.local[0] + 14, crc);
        put32(f.bytes + f.central[0] + 16, crc);
      }

      FILE *fp = fopen(zip, "wb");
      CHECK(fp);
      for (size_t written = 0; written < padding_len; written += sizeof padding)
        CHECK(fwrite(padding, 1, sizeof padding, fp) == sizeof padding);
      for (size_t k = 0; k < dummy_pairs; ++k) {
        size_t remaining = (dummy_pairs - 1 - k) * sizeof pair + f.len;
        put16(eocd + 20, (uint16_t)remaining);
        CHECK(fwrite(pair, 1, sizeof pair, fp) == sizeof pair);
      }
      CHECK(fwrite(f.bytes, 1, f.len, fp) == f.len);
      CHECK(fclose(fp) == 0);
      CHECK(rvn_vfs_mount_zip(&vfs, zip) == expected[variant]);
      if (expected[variant] == RVN_VFS_OK)
        CHECK(read_is(&vfs, "sample", "abc"));
      else
        CHECK(vfs.mount_count == 0);
      rvn_vfs_destroy(&vfs);
    }
  }

  {
    enum { prefix_len = 320 * 1024, locator_size = 20 };
    const size_t len = prefix_len + good.len + locator_size;
    uint8_t *bytes = calloc(len, 1);
    CHECK(bytes);
    memset(bytes, 'x', prefix_len);
    uint8_t *archive = bytes + prefix_len;
    memcpy(archive, good.bytes, good.eocd);
    put16(archive + good.central[0] + 32, locator_size);
    put32(archive + good.central[0] + 42, (uint32_t)(prefix_len + good.local[0]));
    uint8_t *locator = archive + good.eocd;
    put32(locator, 0x07064b50u);
    put32(locator + 16, 1);
    uint8_t *eocd = locator + locator_size;
    memcpy(eocd, good.bytes + good.eocd, good.len - good.eocd);
    put32(eocd + 12, (uint32_t)(good.eocd - good.central[0] + locator_size));
    put32(eocd + 16, (uint32_t)(prefix_len + good.central[0]));
    int saved = save_file(zip, bytes, len);
    free(bytes);
    CHECK(saved);
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    int matches = read_is(&vfs, "sample", "abc");
    rvn_vfs_destroy(&vfs);
    CHECK(matches);
  }

  /* Comment candidates must not exhaust the probe budget. */
  const size_t stubs[] = {0, 64, 70000};
  for (size_t i = 0; i < sizeof stubs / sizeof stubs[0]; ++i) {
    size_t stub = stubs[i];
    f = good;
    put32(f.bytes + f.central[0] + 42, (uint32_t)(f.local[0] + stub));
    put32(f.bytes + f.eocd + 16, (uint32_t)(f.central[0] + stub));
    enum { spam_cds = 600, spam_eocds = 300, spam_cd_size = 47 };
    size_t comment_len = spam_cds * spam_cd_size + spam_eocds * 22;
    put16(f.bytes + f.eocd + 20, (uint16_t)comment_len);
    FILE *fp = fopen(zip, "wb");
    CHECK(fp);
    uint8_t prefix[1024];
    memset(prefix, 'x', sizeof prefix);
    if (stub == 64)
      put32(prefix, 0x04034b50u);
    for (size_t remaining = stub; remaining > 0;) {
      size_t chunk = remaining < sizeof prefix ? remaining : sizeof prefix;
      CHECK(fwrite(prefix, 1, chunk, fp) == chunk);
      remaining -= chunk;
    }
    CHECK(fwrite(f.bytes, 1, f.len, fp) == f.len);
    uint8_t cd[spam_cd_size] = {0};
    put32(cd, 0x02014b50u);
    put16(cd + 28, 1);
    cd[46] = 'a';
    for (size_t k = 0; k < spam_cds; ++k)
      CHECK(fwrite(cd, 1, sizeof cd, fp) == sizeof cd);
    for (size_t k = 0; k < spam_eocds; ++k) {
      uint8_t eocd[22] = {0};
      put32(eocd, 0x06054b50u);
      put16(eocd + 8, (uint16_t)(spam_cds - k));
      put16(eocd + 10, (uint16_t)(spam_cds - k));
      put32(eocd + 12, (uint32_t)((spam_cds - k) * spam_cd_size + k * 22));
      put32(eocd + 16, (uint32_t)(stub + f.len + k * spam_cd_size));
      put16(eocd + 20, (uint16_t)((spam_eocds - 1 - k) * 22));
      CHECK(fwrite(eocd, 1, sizeof eocd, fp) == sizeof eocd);
    }
    CHECK(fclose(fp) == 0);
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_is(&vfs, "sample", "abc"));
    rvn_vfs_destroy(&vfs);
  }

  {
    enum { stub = 64, dummy_pairs = 1500, locator_size = 20, pair_size = 42 };
    const size_t comment_len = dummy_pairs * pair_size;
    const size_t len = stub + good.len + comment_len;
    uint8_t *bytes = calloc(len, 1);
    CHECK(bytes);
    memset(bytes, 'x', stub);
    uint8_t *archive = bytes + stub;
    memcpy(archive, good.bytes, good.len);
    put32(archive + good.central[0] + 42, (uint32_t)(stub + good.local[0]));
    put32(archive + good.eocd + 16, (uint32_t)(stub + good.central[0]));
    put16(archive + good.eocd + 20, (uint16_t)comment_len);
    uint8_t *comment = archive + good.len;
    for (size_t k = 0; k < dummy_pairs; ++k) {
      uint8_t *locator = comment + k * pair_size;
      put32(locator, 0x07064b50u);
      put32(locator + 16, 1);
      uint8_t *eocd = locator + locator_size;
      put32(eocd, 0x06054b50u);
      memset(eocd + 4, 0xff, 16);
      put16(eocd + 20, (uint16_t)((dummy_pairs - 1 - k) * pair_size));
    }
    int saved = save_file(zip, bytes, len);
    free(bytes);
    CHECK(saved);
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    int matches = read_is(&vfs, "sample", "abc");
    rvn_vfs_destroy(&vfs);
    CHECK(matches);
  }

  {
    char payload[1701];
    memset(payload, 'p', sizeof payload - 1);
    payload[sizeof payload - 1] = '\0';
    const struct fixture_entry pad = {"pad1700", payload, 0, 0};
    const struct {
      size_t stub;
      int adjusted;
    } cases[] = {{64, 1}, {64, 0}, {500, 1}};
    enum { dummy_cds = 1000, dummy_eocds = 300,
           cd_size = 46, eocd_size = 22 };
    const size_t comment_len = dummy_cds * cd_size + dummy_eocds * eocd_size;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
      make_zip(&f, &pad, 1);
      size_t stub = cases[i].stub;
      size_t cd_start = stub + f.len;
      size_t tail_size = stub == 500 ? dummy_eocds * (cd_size + eocd_size) : comment_len;
      size_t len = cd_start + tail_size;
      if (cases[i].adjusted) {
        put32(f.bytes + f.central[0] + 42, (uint32_t)(stub + f.local[0]));
        put32(f.bytes + f.eocd + 16, (uint32_t)(stub + f.central[0]));
      }
      put16(f.bytes + f.eocd + 20, (uint16_t)tail_size);
      uint8_t *bytes = calloc(len, 1);
      CHECK(bytes);
      memset(bytes, 'x', stub);
      memcpy(bytes + stub, f.bytes, f.len);
      uint8_t *comment = bytes + cd_start;
      if (stub != 500) {
        for (size_t k = 0; k < dummy_cds; ++k)
          put32(comment + k * cd_size, 0x02014b50u);
      }
      for (size_t k = 0; k < dummy_eocds; ++k) {
        size_t cd_bytes = dummy_cds * cd_size + k * eocd_size;
        size_t candidate_cd = cd_start;
        uint16_t count = dummy_cds;
        size_t base = (stub == 500 ? 0 : stub) + 1 + k;
        if (stub == 500) {
          candidate_cd += k * (cd_size + eocd_size);
          cd_bytes = cd_size;
          count = 1;
          put32(bytes + candidate_cd, 0x02014b50u);
        }
        uint8_t *eocd = bytes + candidate_cd + cd_bytes;
        put32(eocd, 0x06054b50u);
        put16(eocd + 8, count);
        put16(eocd + 10, count);
        put32(eocd + 12, (uint32_t)cd_bytes);
        put32(eocd + 16, (uint32_t)(candidate_cd - base));
        put16(eocd + 20, (uint16_t)(bytes + len - (eocd + eocd_size)));
      }
      int saved = save_file(zip, bytes, len);
      free(bytes);
      CHECK(saved);
      CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
      int matches = read_is(&vfs, "pad1700", payload);
      rvn_vfs_destroy(&vfs);
      CHECK(matches);
    }
  }

  {
    enum { dummy_cds = 600, dummy_eocds = 450, comment_eocds = 100,
           local_size = 30, cd_size = 46, eocd_size = 22, name_size = 3 };
    const struct fixture_entry entry = {"000", "", 0, 0};
    const struct fixture_entry child_entry = {"child", "ok", 0, 0};
    const struct fixture_entry outer_entry = {"nested.zip", "", 0, 0};
    struct fixture entry_zip, child;
    make_zip(&entry_zip, &entry, 1);
    make_zip(&child, &child_entry, 1);
    const size_t cd_start = dummy_cds * (local_size + name_size);
    const size_t cd_bytes = dummy_cds * (cd_size + name_size);
    const size_t eocd_start = cd_start + cd_bytes;
    const size_t stub = eocd_start + dummy_eocds * eocd_size;
    const enum rvn_vfs_err expected[] = {
      RVN_VFS_OK, RVN_VFS_ERR_UNSUPPORTED, RVN_VFS_ERR_FORMAT
    };
    for (size_t i = 0; i < sizeof expected / sizeof expected[0]; ++i) {
      size_t comment_len = 0;
      if (expected[i] == RVN_VFS_OK) {
        f = good;
        comment_len = comment_eocds * eocd_size;
        put16(f.bytes + f.eocd + 20, (uint16_t)comment_len);
      } else {
        make_zip(&f, &outer_entry, 1);
        size_t cd = f.central[0];
        size_t outer_cd_bytes = f.eocd - cd;
        memmove(f.bytes + cd + child.len, f.bytes + cd, f.len - cd);
        f.central[0] += child.len;
        f.eocd += child.len;
        f.len += child.len;
        put16(child.bytes + child.eocd + 20,
              (uint16_t)(outer_cd_bytes + eocd_size +
                         (expected[i] == RVN_VFS_ERR_UNSUPPORTED ? 76 : 0)));
        memcpy(f.bytes + cd, child.bytes, child.len);
        uint8_t *central = f.bytes + f.central[0];
        uint32_t crc = fixture_crc32_bytes(child.bytes, child.len);
        put32(f.bytes + 14, crc);
        put32(f.bytes + 18, (uint32_t)child.len);
        put32(f.bytes + 22, (uint32_t)child.len);
        put32(central + 16, crc);
        put32(central + 20, (uint32_t)child.len);
        put32(central + 24, (uint32_t)child.len);
        put32(f.bytes + f.eocd + 16, (uint32_t)f.central[0]);
        if (expected[i] == RVN_VFS_ERR_UNSUPPORTED) {
          uint8_t *record = f.bytes + f.eocd;
          insert_zip64_locator(&f);
          put32(record + 24, 1);
          put32(record + 32, 1);
          put32(record + 40, (uint32_t)outer_cd_bytes);
          put32(record + 48, (uint32_t)f.central[0]);
          memset(f.bytes + f.eocd + 8, 0xff, 12);
        } else {
          put32(f.bytes, 0);
        }
      }

      size_t len = stub + f.len + comment_len;
      uint8_t *bytes = calloc(len, 1);
      CHECK(bytes);
      for (size_t k = 0; k < dummy_cds; ++k) {
        size_t local_off = k * (local_size + name_size);
        uint8_t *local = bytes + local_off;
        uint8_t *central = bytes + cd_start + k * (cd_size + name_size);
        char name[name_size + 1];
        CHECK(snprintf(name, sizeof name, "%03u", (unsigned)k) == name_size);
        memcpy(local, entry_zip.bytes, local_size);
        memcpy(local + local_size, name, name_size);
        memcpy(central, entry_zip.bytes + entry_zip.central[0], cd_size);
        memcpy(central + cd_size, name, name_size);
        put32(central + 42, (uint32_t)local_off);
      }
      /* Each candidate fails only after walking the preceding directory entries. */
      put32(bytes + eocd_start - cd_size - name_size, 0);
      for (size_t k = 0; k < dummy_eocds; ++k) {
        size_t off = eocd_start + k * eocd_size;
        uint8_t *eocd = bytes + off;
        put32(eocd, 0x06054b50u);
        put16(eocd + 8, dummy_cds);
        put16(eocd + 10, dummy_cds);
        put32(eocd + 12, (uint32_t)(off - cd_start));
        put32(eocd + 16, (uint32_t)cd_start);
        put16(eocd + 20, (uint16_t)(len - off - eocd_size));
      }
      memcpy(bytes + stub, f.bytes, f.len);
      for (size_t k = 0; k < comment_len / eocd_size; ++k) {
        size_t off = stub + f.len + k * eocd_size;
        uint8_t *eocd = bytes + off;
        put32(eocd, 0x06054b50u);
        put32(eocd + 16, (uint32_t)off);
        put16(eocd + 20, (uint16_t)(len - off - eocd_size));
      }
      int saved = save_file(zip, bytes, len);
      free(bytes);
      CHECK(saved);
      CHECK(rvn_vfs_mount_zip(&vfs, zip) == expected[i]);
      if (expected[i] == RVN_VFS_OK) {
        CHECK(read_is(&vfs, "sample", "abc"));
        rvn_vfs_destroy(&vfs);
      } else {
        CHECK(vfs.mount_count == 0);
      }
    }
  }

  {
    enum { stub = 64, extension_size = 307200, record_size = 56,
           locator_size = 20, eocd_size = 22 };
    const struct fixture_entry outer_entry = {"nested.zip", "", 0, 0};
    const struct fixture_entry child_entry = {"child", "ok", 0, 0};
    struct fixture child;
    make_zip(&f, &outer_entry, 1);
    make_zip(&child, &child_entry, 1);
    size_t cd_bytes = f.eocd - f.central[0];
    size_t record_off = stub + f.eocd;
    insert_zip64_locator(&f);
    size_t extension_off = record_off + record_size;
    size_t locator_off = extension_off + extension_size;
    size_t child_off = locator_off - 4096;
    size_t len = stub + f.len + extension_size;
    put16(child.bytes + child.eocd + 20, (uint16_t)(len - child_off - child.len));

    const struct {
      int sentinel;
      int extra_record;
    } cases[] = {{1, 0}, {0, 0}, {1, 1}};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
      uint8_t *bytes = calloc(len, 1);
      CHECK(bytes);
      memset(bytes, 'x', stub);
      memcpy(bytes + stub, f.bytes, extension_off - stub);
      memcpy(bytes + locator_off, f.bytes + f.eocd - locator_size,
             locator_size + eocd_size);
      uint8_t *record = bytes + record_off;
      put32(record + 4, 44 + extension_size);
      put32(record + 24, 1);
      put32(record + 32, 1);
      put32(record + 40, (uint32_t)cd_bytes);
      put32(record + 48, (uint32_t)f.central[0]);
      memcpy(bytes + child_off, child.bytes, child.len);
      if (cases[i].sentinel)
        memset(bytes + locator_off + locator_size + 8, 0xff, 12);
      if (cases[i].extra_record) {
        size_t extra_off = locator_off - 1024;
        uint8_t *extra = bytes + extra_off;
        memcpy(extra, record, record_size);
        put32(extra + 4, (uint32_t)(locator_off - extra_off - 12));
      }
      int saved = save_file(zip, bytes, len);
      free(bytes);
      CHECK(saved);
      CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_ERR_UNSUPPORTED);
      CHECK(vfs.mount_count == 0);
    }
  }

  {
    char payload[701];
    memset(payload, 'p', sizeof payload - 1);
    payload[sizeof payload - 1] = '\0';
    const struct fixture_entry pad = {"pad", payload, 0, 0};
    make_zip(&f, &pad, 1);

    /* A directory backed by the local header at byte zero ends probing early. */
    enum { dummy_cds = 800, dummy_eocds = 600, cd_size = 46, eocd_size = 22 };
    const size_t comment_len = dummy_cds * cd_size + dummy_eocds * eocd_size;
    put16(f.bytes + f.eocd + 20, (uint16_t)comment_len);
    uint8_t *bytes = calloc(f.len + comment_len, 1);
    CHECK(bytes);
    memcpy(bytes, f.bytes, f.len);
    uint8_t *comment = bytes + f.len;
    for (size_t k = 0; k < dummy_cds; ++k)
      put32(comment + k * cd_size, 0x02014b50u);
    for (size_t k = 0; k < dummy_eocds; ++k) {
      size_t cd_bytes = dummy_cds * cd_size + k * eocd_size;
      uint8_t *eocd = comment + cd_bytes;
      put32(eocd, 0x06054b50u);
      put16(eocd + 8, dummy_cds);
      put16(eocd + 10, dummy_cds);
      put32(eocd + 12, (uint32_t)cd_bytes);
      put32(eocd + 16, (uint32_t)(k + 1));
      put16(eocd + 20, (uint16_t)((dummy_eocds - 1 - k) * eocd_size));
    }
    int saved = save_file(zip, bytes, f.len + comment_len);
    free(bytes);
    CHECK(saved);
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    int matches = read_is(&vfs, "pad", payload);
    rvn_vfs_destroy(&vfs);
    CHECK(matches);
  }

  make_zip(&f, NULL, 0);
  memmove(f.bytes + 16, f.bytes, f.len);
  memset(f.bytes, 'x', 16);
  f.eocd += 16;
  f.len += 16;
  CHECK(save_file(zip, f.bytes, f.len));
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
  int empty = list_is(&vfs, "", NULL, 0);
  rvn_vfs_destroy(&vfs);
  CHECK(empty);

  put32(f.bytes + f.eocd + 16, 16);
  CHECK(save_file(zip, f.bytes, f.len));
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
  CHECK(list_is(&vfs, "", NULL, 0));
  rvn_vfs_destroy(&vfs);

  {
    const struct fixture_entry child = {"child", "bad", 0, 0};
    struct fixture child_zip;
    make_zip(&child_zip, &child, 1);
    char placeholder[sizeof child_zip.bytes];
    memset(placeholder, 'x', child_zip.len);
    placeholder[child_zip.len] = '\0';
    const struct fixture_entry outer = {"nested.zip", placeholder, 0, 0};
    make_zip(&f, &outer, 1);
    size_t inner_base = f.local[0] + 30 + strlen(outer.name);
    put16(child_zip.bytes + child_zip.eocd + 20,
          (uint16_t)(f.len - (inner_base + child_zip.eocd + 22)));
    memcpy(f.bytes + inner_base, child_zip.bytes, child_zip.len);
    crc = fixture_crc32_bytes(child_zip.bytes, child_zip.len);
    put32(f.bytes + f.local[0] + 14, crc);
    put32(f.bytes + f.central[0] + 16, crc);

    const size_t stub_len = 64;
    memmove(f.bytes + stub_len, f.bytes, f.len);
    memset(f.bytes, 'x', stub_len);
    f.len += stub_len;
    CHECK(save_file(zip, f.bytes, f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    uint8_t *data;
    size_t len;
    enum rvn_vfs_err err = rvn_vfs_read(&vfs, "nested.zip", child_zip.len, &data, &len);
    int matches = 0;
    if (err == RVN_VFS_OK) {
      matches = len == child_zip.len && !memcmp(data, child_zip.bytes, len);
      free(data);
    }
    enum rvn_vfs_err child_err = read_result(&vfs, "child", 100);
    rvn_vfs_destroy(&vfs);
    CHECK(err == RVN_VFS_OK && matches);
    CHECK(child_err == RVN_VFS_ERR_NOT_FOUND);

    f.bytes[stub_len] ^= 0x80;
    CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));
  }

  make_zip(&f, NULL, 0);
  memmove(f.bytes + 1, f.bytes, f.len);
  f.bytes[0] = 0;
  ++f.len;
  ++f.eocd;
  put32(f.bytes + f.eocd + 12, 1);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));

  const struct fixture_entry encrypted[] = {
    {"encrypted", "............x", 0, 1}, {"ok", "ok", 0, 0}
  };
  make_zip(&f, encrypted, 2);
  put32(f.bytes + f.local[0] + 14, fixture_crc32("x"));
  put32(f.bytes + f.local[0] + 22, 1);
  put32(f.bytes + f.central[0] + 16, fixture_crc32("x"));
  put32(f.bytes + f.central[0] + 24, 1);
  CHECK(save_file(zip, f.bytes, f.len));
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
  CHECK(read_is(&vfs, "ok", "ok"));
  CHECK(read_result(&vfs, "encrypted", 100) == RVN_VFS_ERR_UNSUPPORTED);
  rvn_vfs_destroy(&vfs);

  const struct fixture_entry pair[] = {
    {"first", "abc", 0, 0}, {"second", "def", 0, 0}
  };
  make_zip(&f, pair, 2);
  put32(f.bytes + f.central[1] + 42, (uint32_t)f.local[0]);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));

  make_zip(&f, pair, 2);
  put32(f.bytes + 18, 4);
  put32(f.bytes + 22, 4);
  put32(f.bytes + f.central[0] + 20, 4);
  put32(f.bytes + f.central[0] + 24, 4);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));

  make_zip(&f, pair, 2);
  put16(f.bytes + 28, 1);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));

  make_zip(&f, pair, 2);
  size_t dd_off = f.local[1];
  memmove(f.bytes + dd_off + 12, f.bytes + dd_off, f.len - dd_off);
  f.len += 12;
  f.eocd += 12;
  f.central[0] += 12;
  f.central[1] += 12;
  f.local[1] += 12;
  put32(f.bytes + f.eocd + 16, (uint32_t)f.central[0]);
  put32(f.bytes + f.central[1] + 42, (uint32_t)f.local[1]);
  put16(f.bytes + 6, 8);
  put16(f.bytes + f.central[0] + 8, 8);
  put32(f.bytes + dd_off, 0x08074b50u);
  put32(f.bytes + dd_off + 4, fixture_crc32("abc"));
  put32(f.bytes + dd_off + 8, 3);
  CHECK(bad_archive(zip, &f, RVN_VFS_ERR_FORMAT));

  f = good;
  put16(f.bytes + e + 20, UINT16_MAX);
  FILE *fp = fopen(zip, "wb");
  CHECK(fp);
  int written = fwrite(f.bytes, 1, f.len, fp) == f.len;
  for (unsigned i = 0; written && i < UINT16_MAX; ++i)
    written = fputc('q', fp) != EOF;
  CHECK(!fclose(fp) && written);
  CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
  CHECK(read_is(&vfs, "sample", "abc"));
  rvn_vfs_destroy(&vfs);

  {
    const off_t len = (off_t)(16u * 1024u * 1024u);
    uint8_t tail[42] = {0};
    put32(tail, 0x07064b50u);
    put32(tail + 16, 1);
    put32(tail + 20, 0x06054b50u);
    memset(tail + 24, 0xff, 16);
    int fd = open(zip, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    CHECK(ftruncate(fd, len) == 0);
    CHECK(pwrite(fd, tail, sizeof tail, len - (off_t)sizeof tail) == (ssize_t)sizeof tail);
    CHECK(close(fd) == 0);
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_ERR_LIMIT);
    CHECK(vfs.mount_count == 0);
    rvn_vfs_destroy(&vfs);
  }

  {
    const size_t len = 67108, child_base = 86, outer_eocd = 67086;
    const uint32_t payload_len = 66000;
    uint8_t *bytes = calloc(1, len);
    CHECK(bytes);

    const struct fixture_entry outer = {"outer", "", 0, 0};
    make_zip(&f, &outer, 1);
    memcpy(bytes, f.bytes, f.eocd);
    put16(bytes + f.central[0] + 30, 34000);
    put16(bytes + f.central[0] + 32, 33000);
    memcpy(bytes + outer_eocd, f.bytes + f.eocd, 22);
    put32(bytes + outer_eocd + 12, UINT32_MAX);
    put32(bytes + outer_eocd + 16, UINT32_MAX);

    const struct fixture_entry child = {"child", "", 0, 0};
    make_zip(&f, &child, 1);
    uint8_t *child_zip = bytes + child_base;
    const size_t child_len = f.len + payload_len;
    memcpy(child_zip, f.bytes, f.central[0]);
    uint8_t *payload = child_zip + f.central[0];
    memset(payload, 'z', payload_len);
    uint32_t child_crc = fixture_crc32_bytes(payload, payload_len);
    uint8_t *child_cd = payload + payload_len;
    memcpy(child_cd, f.bytes + f.central[0], f.len - f.central[0]);
    put32(child_zip + 14, child_crc);
    put32(child_zip + 18, payload_len);
    put32(child_zip + 22, payload_len);
    put32(child_cd + 16, child_crc);
    put32(child_cd + 20, payload_len);
    put32(child_cd + 24, payload_len);
    uint8_t *child_eocd = child_zip + child_len - 22;
    put32(child_eocd + 16, (uint32_t)(f.central[0] + payload_len));
    put16(child_eocd + 20, (uint16_t)(len - (child_base + child_len)));

    int saved = save_file(zip, bytes, len);
    free(bytes);
    CHECK(saved);
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_ERR_UNSUPPORTED);
    CHECK(vfs.mount_count == 0);
    rvn_vfs_destroy(&vfs);
  }

  {
    const uint32_t prefix_len = 100u * 1024u;
    const size_t comment_len = 1500u * 22u;
    const size_t len = prefix_len + good.len + comment_len;
    uint8_t *bytes = malloc(len);
    CHECK(bytes);
    memset(bytes, 'x', prefix_len);
    uint8_t *archive = bytes + prefix_len;
    memcpy(archive, good.bytes, good.len);
    put16(archive + good.eocd + 20, (uint16_t)comment_len);
    put32(archive + good.eocd + 16, prefix_len + (uint32_t)good.central[0]);
    put32(archive + good.central[0] + 42, prefix_len + (uint32_t)good.local[0]);

    uint8_t *comment = archive + good.len;
    for (size_t off = 0; off < comment_len; off += 22) {
      uint8_t *record = comment + off;
      put32(record, 0x06054b50u);
      put16(record + 4, 0);
      put16(record + 6, 0);
      put16(record + 8, 1);
      put16(record + 10, 1);
      put32(record + 12, UINT32_MAX);
      put32(record + 16, UINT32_MAX);
      put16(record + 20, (uint16_t)(comment_len - off - 22));
    }

    int saved = save_file(zip, bytes, len);
    free(bytes);
    CHECK(saved);
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_is(&vfs, "sample", "abc"));
    rvn_vfs_destroy(&vfs);
  }

  char deep[4096];
  CHECK(join(deep, sizeof deep, root, "deep") && !mkdir(deep, 0700));
  size_t base = strlen(deep);
  for (unsigned i = 1; i <= RVN_VFS_MAX_DIR_DEPTH + 1; ++i) {
    strcat(deep, "/d");
    CHECK(!mkdir(deep, 0700));
  }
  deep[base] = '\0';
  CHECK(rvn_vfs_mount_dir(&vfs, deep) == RVN_VFS_ERR_LIMIT);
  CHECK(!vfs.mount_count);
  for (int i = RVN_VFS_OK; i <= RVN_VFS_ERR_OOM; ++i)
    CHECK(strcmp(rvn_vfs_strerror((enum rvn_vfs_err)i), "unknown VFS error"));

  {
    const uint32_t prefix_len = 10u * 1024u * 1024u;
    f = good;
    size_t central = f.central[0], eocd = f.eocd;
    uint8_t *comment = f.bytes + eocd;
    memmove(comment + 20, comment, f.len - eocd);
    memset(comment, 0, 20);
    put32(comment, 0x07064b50u);
    put32(comment + 16, 1);
    put16(f.bytes + central + 32, 20);
    f.eocd += 20;
    f.len += 20;
    put32(f.bytes + f.eocd + 12, (uint32_t)(f.eocd - central));
    put32(f.bytes + f.eocd + 16, prefix_len + (uint32_t)central);
    put32(f.bytes + central + 42, prefix_len + (uint32_t)f.local[0]);

    int fd = open(zip, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    int written = ftruncate(fd, (off_t)(prefix_len + f.len)) == 0 &&
                  pwrite(fd, f.bytes, f.len, (off_t)prefix_len) == (ssize_t)f.len;
    CHECK(close(fd) == 0);
    CHECK(written);
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_is(&vfs, "sample", "abc"));
    rvn_vfs_destroy(&vfs);
  }

  for (size_t prefix_len = 0; prefix_len <= 64; prefix_len += 64) {
    f = good;
    size_t central = f.central[0];
    insert_zip64_locator(&f);
    put16(f.bytes + central + 32, 76);
    if (prefix_len) {
      memmove(f.bytes + prefix_len, f.bytes, f.len);
      memset(f.bytes, 'x', prefix_len);
    }

    size_t record_off = prefix_len + central + 46 + 6;
    uint8_t *record = f.bytes + record_off;
    put32(record + 24, 1);
    put32(record + 32, 1);
    put32(record + 40, (uint32_t)(good.eocd - central));
    put32(record + 48, (uint32_t)(prefix_len + central));
    put32(record + 64, (uint32_t)record_off);
    uint8_t *eocd = f.bytes + prefix_len + f.eocd;
    put32(eocd + 12, (uint32_t)(f.eocd - central));
    put32(eocd + 16, (uint32_t)(prefix_len + central));
    put32(f.bytes + prefix_len + central + 42,
          (uint32_t)(prefix_len + good.local[0]));

    CHECK(save_file(zip, f.bytes, prefix_len + f.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_is(&vfs, "sample", "abc"));
    rvn_vfs_destroy(&vfs);
  }

  {
    const size_t len = 436, child_off = 64, dummy_off = 180, shared_cd = 341;
    const size_t eocd1 = 392, eocd2 = 414;
    const struct fixture_entry child_entry = {"child", "ok", 0, 0};
    struct fixture child;
    make_zip(&child, &child_entry, 1);
    put16(child.bytes + child.eocd + 20, (uint16_t)(len - (child_off + child.len)));

    make_zip(&f, &(const struct fixture_entry){"outer", "", 0, 0}, 1);
    put32(f.bytes + 18, 250);
    put32(f.bytes + 22, 250);

    uint8_t *bytes = calloc(1, len);
    CHECK(bytes);
    memcpy(bytes, f.bytes, f.central[0]);
    memcpy(bytes + child_off, child.bytes, child.len);

    put32(bytes + dummy_off, 0x02014b50u);
    put16(bytes + dummy_off + 30, 115);
    memcpy(bytes + shared_cd, f.bytes + f.central[0], f.eocd - f.central[0]);
    put32(bytes + shared_cd + 20, 10);
    put32(bytes + shared_cd + 24, 10);
    put32(bytes + shared_cd + 42, 0);

    put32(bytes + eocd1, 0x06054b50u);
    put16(bytes + eocd1 + 8, 2);
    put16(bytes + eocd1 + 10, 2);
    put32(bytes + eocd1 + 12, (uint32_t)(eocd1 - dummy_off));
    put32(bytes + eocd1 + 16, (uint32_t)dummy_off);
    put16(bytes + eocd1 + 20, (uint16_t)(len - eocd1 - 22));

    put32(bytes + eocd2, 0x06054b50u);
    put16(bytes + eocd2 + 8, 1);
    put16(bytes + eocd2 + 10, 1);
    put32(bytes + eocd2 + 12, (uint32_t)(eocd2 - shared_cd));
    put32(bytes + eocd2 + 16, (uint32_t)shared_cd);

    int saved = save_file(zip, bytes, len);
    free(bytes);
    CHECK(saved);
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_ERR_FORMAT);
    CHECK(vfs.mount_count == 0);
    rvn_vfs_destroy(&vfs);
  }

  {
    enum { dummy_cds = 600, dummy_eocds = 450, local_size = 30,
           cd_size = 46, eocd_size = 22, name_size = 3 };
    const struct fixture_entry entry = {"000", "", 0, 0};
    const struct fixture_entry child_entry = {"child", "ok", 0, 0};
    struct fixture entry_zip, child;
    make_zip(&entry_zip, &entry, 1);
    make_zip(&child, &child_entry, 1);

    char long_name[261];
    memset(long_name, 'a', sizeof long_name - 1);
    long_name[sizeof long_name - 1] = '\0';
    const struct {
      const char *name;
      uint16_t extra_len;
      enum rvn_vfs_err expected;
    } cases[] = {
      {long_name, 0, RVN_VFS_ERR_PATH},
      {"nested.zip", 12, RVN_VFS_ERR_UNSUPPORTED},
    };
    const size_t cd_start = dummy_cds * (local_size + name_size);
    const size_t eocd_start = cd_start + dummy_cds * (cd_size + name_size);
    const size_t stub = eocd_start + dummy_eocds * eocd_size;

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
      make_zip(&f, &(const struct fixture_entry){cases[i].name, "", 0, 0}, 1);
      size_t extra_len = cases[i].extra_len;
      size_t child_off = f.central[0];
      size_t outer_cd = child_off + child.len;
      size_t central_len = f.eocd - f.central[0];
      size_t outer_eocd = outer_cd + central_len + extra_len;
      size_t outer_len = outer_eocd + eocd_size;
      size_t len = stub + outer_len;
      uint8_t *bytes = calloc(len, 1);
      CHECK(bytes);

      for (size_t k = 0; k < dummy_cds; ++k) {
        size_t local_off = k * (local_size + name_size);
        uint8_t *local = bytes + local_off;
        uint8_t *central = bytes + cd_start + k * (cd_size + name_size);
        char name[name_size + 1];
        CHECK(snprintf(name, sizeof name, "%03u", (unsigned)k) == name_size);
        memcpy(local, entry_zip.bytes, local_size);
        memcpy(local + local_size, name, name_size);
        memcpy(central, entry_zip.bytes + entry_zip.central[0], cd_size);
        memcpy(central + cd_size, name, name_size);
        put32(central + 42, (uint32_t)local_off);
      }
      put32(bytes + eocd_start - cd_size - name_size, 0);
      for (size_t k = 0; k < dummy_eocds; ++k) {
        size_t off = eocd_start + k * eocd_size;
        uint8_t *eocd = bytes + off;
        put32(eocd, 0x06054b50u);
        put16(eocd + 8, dummy_cds);
        put16(eocd + 10, dummy_cds);
        put32(eocd + 12, (uint32_t)(off - cd_start));
        put32(eocd + 16, (uint32_t)cd_start);
        put16(eocd + 20, (uint16_t)(len - off - eocd_size));
      }

      uint8_t *outer = bytes + stub;
      uint8_t *central = outer + outer_cd;
      uint8_t *eocd = outer + outer_eocd;
      put16(child.bytes + child.eocd + 20, (uint16_t)(outer_len - outer_cd));
      uint32_t crc = fixture_crc32_bytes(child.bytes, child.len);
      memcpy(outer, f.bytes, child_off);
      memcpy(outer + child_off, child.bytes, child.len);
      memcpy(central, f.bytes + f.central[0], central_len);
      memcpy(eocd, f.bytes + f.eocd, eocd_size);
      put32(outer + 14, crc);
      put32(outer + 18, (uint32_t)child.len);
      put32(outer + 22, (uint32_t)child.len);
      put32(central + 16, crc);
      put32(central + 20, (uint32_t)child.len);
      put32(central + 24, (uint32_t)child.len);
      if (extra_len) {
        uint8_t *extra = central + central_len;
        put16(central + 30, (uint16_t)extra_len);
        put32(central + 42, UINT32_MAX);
        put16(extra, 0x0001);
        put16(extra + 2, 8);
      }
      put32(eocd + 12, (uint32_t)(central_len + extra_len));
      put32(eocd + 16, (uint32_t)outer_cd);

      int saved = save_file(zip, bytes, len);
      free(bytes);
      CHECK(saved);
      CHECK(rvn_vfs_mount_zip(&vfs, zip) == cases[i].expected);
      CHECK(vfs.mount_count == 0);
      rvn_vfs_destroy(&vfs);
    }
  }

  {
    const size_t stub_len = 128, eocd_off = 76, eocd_size = 22;
    size_t len = stub_len + good.len;
    uint8_t *bytes = calloc(len, 1);
    CHECK(bytes);
    put32(bytes, 0x06064b50u);
    put32(bytes + 4, 44);
    put32(bytes + 56, 0x07064b50u);
    put32(bytes + 72, 1);
    put32(bytes + eocd_off, 0x06054b50u);
    put16(bytes + eocd_off + 20, (uint16_t)(len - eocd_off - eocd_size));

    uint8_t *archive = bytes + stub_len;
    memcpy(archive, good.bytes, good.len);
    put32(archive + good.central[0] + 42, (uint32_t)(stub_len + good.local[0]));
    put32(archive + good.eocd + 16, (uint32_t)(stub_len + good.central[0]));

    int saved = save_file(zip, bytes, len);
    free(bytes);
    CHECK(saved);
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_is(&vfs, "sample", "abc"));
    rvn_vfs_destroy(&vfs);
  }

  {
    const size_t stub_len = 128, eocd_off = 76, eocd_size = 22;
    struct fixture empty_zip;
    make_zip(&empty_zip, NULL, 0);
    put32(empty_zip.bytes + empty_zip.eocd + 16, (uint32_t)stub_len);

    for (size_t dsig_size = 0; dsig_size <= 6; dsig_size += 6) {
      size_t len = stub_len + dsig_size + empty_zip.len;
      uint8_t *bytes = calloc(len, 1);
      CHECK(bytes);
      put32(bytes, 0x06064b50u);
      put32(bytes + 4, 44);
      put32(bytes + 56, 0x07064b50u);
      put32(bytes + 72, 1);
      put32(bytes + eocd_off, 0x06054b50u);
      put16(bytes + eocd_off + 20, (uint16_t)(len - eocd_off - eocd_size));

      uint8_t *archive = bytes + stub_len;
      if (dsig_size) {
        put32(archive, 0x05054b50u);
        put16(archive + 4, 0);
      }
      memcpy(archive + dsig_size, empty_zip.bytes, empty_zip.len);
      put32(archive + dsig_size + empty_zip.eocd + 12, (uint32_t)dsig_size);

      int saved = save_file(zip, bytes, len);
      free(bytes);
      CHECK(saved);
      CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
      CHECK(list_is(&vfs, "", NULL, 0));
      rvn_vfs_destroy(&vfs);
    }
  }

  {
    struct fixture empty_zip;
    make_zip(&empty_zip, NULL, 0);
    for (size_t dsig_size = 0; dsig_size <= 6; dsig_size += 6) {
      for (size_t with_locator = 0; with_locator < 2; ++with_locator) {
        size_t comment_off = dsig_size + empty_zip.len;
        struct fixture z64;
        if (with_locator) {
          make_disjoint_zip64(&z64, &good, comment_off);
        } else {
          z64 = good;
          put32(z64.bytes + z64.central[0] + 42,
                (uint32_t)(comment_off + good.local[0]));
          put32(z64.bytes + z64.eocd + 12, (uint32_t)(good.eocd - good.central[0]));
          put32(z64.bytes + z64.eocd + 16, UINT32_MAX);
        }

        f = empty_zip;
        if (dsig_size) {
          memmove(f.bytes + dsig_size, f.bytes, f.len);
          put32(f.bytes, 0x05054b50u);
          put16(f.bytes + 4, 0);
        }
        uint8_t *eocd = f.bytes + dsig_size + f.eocd;
        put32(eocd + 12, (uint32_t)dsig_size);
        put16(eocd + 20, (uint16_t)z64.len);
        memcpy(f.bytes + comment_off, z64.bytes, z64.len);

        CHECK(save_file(zip, f.bytes, comment_off + z64.len));
        CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_ERR_FORMAT);
        CHECK(vfs.mount_count == 0);
        rvn_vfs_destroy(&vfs);
      }
    }
  }

  {
    enum { dummy_cds = 600, dummy_eocds = 450, local_size = 30,
           cd_size = 46, eocd_size = 22, name_size = 3 };
    const struct fixture_entry entry = {"000", "", 0, 0};
    struct fixture entry_zip;
    struct fixture inner;
    make_zip(&entry_zip, &entry, 1);
    make_zip(&inner, &(const struct fixture_entry){"comment-file", "xyz", 0, 0}, 1);

    const size_t cd_start = dummy_cds * (local_size + name_size);
    const size_t eocd_start = cd_start + dummy_cds * (cd_size + name_size);
    const size_t stub = eocd_start + dummy_eocds * eocd_size;

    for (size_t variant = 0; variant < 2; ++variant) {
      if (variant == 0) {
        f = good;
      } else {
        make_zip(&f, NULL, 0);
      }
      size_t inner_off = stub + f.len;
      size_t len = inner_off + inner.len;
      uint8_t *bytes = calloc(len, 1);
      CHECK(bytes);

      for (size_t k = 0; k < dummy_cds; ++k) {
        size_t local_off = k * (local_size + name_size);
        uint8_t *local = bytes + local_off;
        uint8_t *central = bytes + cd_start + k * (cd_size + name_size);
        char name[name_size + 1];
        CHECK(snprintf(name, sizeof name, "%03u", (unsigned)k) == name_size);
        memcpy(local, entry_zip.bytes, local_size);
        memcpy(local + local_size, name, name_size);
        memcpy(central, entry_zip.bytes + entry_zip.central[0], cd_size);
        memcpy(central + cd_size, name, name_size);
        put32(central + 42, (uint32_t)local_off);
      }
      put32(bytes + eocd_start - cd_size - name_size, 0);
      for (size_t k = 0; k < dummy_eocds; ++k) {
        size_t off = eocd_start + k * eocd_size;
        uint8_t *eocd = bytes + off;
        put32(eocd, 0x06054b50u);
        put16(eocd + 8, dummy_cds);
        put16(eocd + 10, dummy_cds);
        put32(eocd + 12, (uint32_t)(off - cd_start));
        put32(eocd + 16, (uint32_t)cd_start);
        put16(eocd + 20, (uint16_t)(len - off - eocd_size));
      }

      uint8_t *outer = bytes + stub;
      memcpy(outer, f.bytes, f.len);
      if (variant == 0) {
        put32(outer + good.central[0] + 42, (uint32_t)(stub + good.local[0]));
        put32(outer + f.eocd + 16, (uint32_t)(stub + good.central[0]));
      } else {
        put32(outer + f.eocd + 16, (uint32_t)stub);
      }
      put16(outer + f.eocd + 20, (uint16_t)inner.len);

      uint8_t *comment = bytes + inner_off;
      memcpy(comment, inner.bytes, inner.len);
      put32(comment + inner.central[0] + 42,
            (uint32_t)(inner_off + inner.local[0]));
      put32(comment + inner.eocd + 16, (uint32_t)(inner_off + inner.central[0]));

      int saved = save_file(zip, bytes, len);
      free(bytes);
      CHECK(saved);
      if (variant == 0) {
        CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
        CHECK(read_is(&vfs, "sample", "abc"));
        CHECK(read_result(&vfs, "comment-file", 100) == RVN_VFS_ERR_NOT_FOUND);
      } else {
        CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_ERR_FORMAT);
        CHECK(vfs.mount_count == 0);
      }
      rvn_vfs_destroy(&vfs);
    }
  }

  {
    enum { dummy_cds = 600, dummy_eocds = 450, local_size = 30,
           cd_size = 46, eocd_size = 22, name_size = 3 };
    const struct fixture_entry entry = {"000", "", 0, 0};
    struct fixture entry_zip, empty_zip, z64;
    make_zip(&entry_zip, &entry, 1);
    make_zip(&empty_zip, NULL, 0);

    const size_t cd_start = dummy_cds * (local_size + name_size);
    const size_t eocd_start = cd_start + dummy_cds * (cd_size + name_size);
    const size_t stub = eocd_start + dummy_eocds * eocd_size;
    make_disjoint_zip64(&z64, &good, stub + empty_zip.len);

    for (size_t variant = 0; variant < 3; ++variant) {
      size_t dsig_size = variant == 1 ? 6 : 0;
      size_t comment_len = variant == 2 ? z64.len : 0;
      size_t comment_off = stub + dsig_size + empty_zip.len;
      size_t len = comment_off + comment_len;
      uint8_t *bytes = calloc(len, 1);
      CHECK(bytes);

      for (size_t k = 0; k < dummy_cds; ++k) {
        size_t local_off = k * (local_size + name_size);
        uint8_t *local = bytes + local_off;
        uint8_t *central = bytes + cd_start + k * (cd_size + name_size);
        char name[name_size + 1];
        CHECK(snprintf(name, sizeof name, "%03u", (unsigned)k) == name_size);
        memcpy(local, entry_zip.bytes, local_size);
        memcpy(local + local_size, name, name_size);
        memcpy(central, entry_zip.bytes + entry_zip.central[0], cd_size);
        memcpy(central + cd_size, name, name_size);
        put32(central + 42, (uint32_t)local_off);
      }
      put32(bytes + eocd_start - cd_size - name_size, 0);
      for (size_t k = 0; k < dummy_eocds; ++k) {
        size_t off = eocd_start + k * eocd_size;
        uint8_t *eocd = bytes + off;
        put32(eocd, 0x06054b50u);
        put16(eocd + 8, dummy_cds);
        put16(eocd + 10, dummy_cds);
        put32(eocd + 12, (uint32_t)(off - cd_start));
        put32(eocd + 16, (uint32_t)cd_start);
        put16(eocd + 20, (uint16_t)(len - off - eocd_size));
      }

      uint8_t *archive = bytes + stub;
      if (dsig_size) {
        put32(archive, 0x05054b50u);
        put16(archive + 4, 0);
      }
      memcpy(archive + dsig_size, empty_zip.bytes, empty_zip.len);
      uint8_t *eocd = archive + dsig_size + empty_zip.eocd;
      put32(eocd + 12, (uint32_t)dsig_size);
      put32(eocd + 16, (uint32_t)stub);
      put16(eocd + 20, (uint16_t)comment_len);
      if (comment_len)
        memcpy(bytes + comment_off, z64.bytes, comment_len);

      int saved = save_file(zip, bytes, len);
      free(bytes);
      CHECK(saved);
      if (variant == 2) {
        CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_ERR_FORMAT);
        CHECK(vfs.mount_count == 0);
      } else {
        CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
        CHECK(list_is(&vfs, "", NULL, 0));
      }
      rvn_vfs_destroy(&vfs);
    }
  }

  {
    enum { dummy_cds = 10000, dummy_eocds = 60, local_size = 30,
           cd_size = 46, eocd_size = 22, name_size = 5 };
    const struct fixture_entry entry = {"00000", "", 0, 0};
    struct fixture entry_zip;
    make_zip(&entry_zip, &entry, 1);

    const size_t cd_start = dummy_cds * (local_size + name_size);
    const size_t eocd_start = cd_start + dummy_cds * (cd_size + name_size);
    const size_t stub = eocd_start + dummy_eocds * eocd_size;
    const size_t len = stub + good.len;
    CHECK(dummy_eocds * eocd_size + good.len <= UINT16_MAX);
    uint8_t *bytes = calloc(len, 1);
    CHECK(bytes);

    for (size_t k = 0; k < dummy_cds; ++k) {
      size_t local_off = k * (local_size + name_size);
      uint8_t *local = bytes + local_off;
      uint8_t *central = bytes + cd_start + k * (cd_size + name_size);
      char name[name_size + 1];
      CHECK(snprintf(name, sizeof name, "%05u", (unsigned)k) == name_size);
      memcpy(local, entry_zip.bytes, local_size);
      memcpy(local + local_size, name, name_size);
      memcpy(central, entry_zip.bytes + entry_zip.central[0], cd_size);
      memcpy(central + cd_size, name, name_size);
      put32(central + 42, (uint32_t)local_off);
    }
    put32(bytes + eocd_start - cd_size - name_size, 0);
    for (size_t k = 0; k < dummy_eocds; ++k) {
      size_t off = eocd_start + k * eocd_size;
      uint8_t *eocd = bytes + off;
      put32(eocd, 0x06054b50u);
      put16(eocd + 8, dummy_cds);
      put16(eocd + 10, dummy_cds);
      put32(eocd + 12, (uint32_t)(off - cd_start));
      put32(eocd + 16, (uint32_t)cd_start);
      put16(eocd + 20, (uint16_t)(len - off - eocd_size));
    }

    uint8_t *archive = bytes + stub;
    memcpy(archive, good.bytes, good.len);
    put32(archive + good.central[0] + 42, (uint32_t)(stub + good.local[0]));
    put32(archive + good.eocd + 16, (uint32_t)(stub + good.central[0]));

    int saved = save_file(zip, bytes, len);
    free(bytes);
    CHECK(saved);
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_ERR_LIMIT);
    CHECK(vfs.mount_count == 0);
    rvn_vfs_destroy(&vfs);
  }

  /* Duplicate paths matter only in the selected archive. */
  {
    const struct fixture_entry duplicates[] = {
      {"dup", "1", 0, 0}, {"DUP", "2", 0, 0}
    };
    struct fixture duplicate_zip, child;
    make_zip(&duplicate_zip, duplicates, 2);
    make_zip(&child, &(const struct fixture_entry){"child", "ok", 0, 0}, 1);

    f = duplicate_zip;
    size_t prefix_len = f.len;
    CHECK(prefix_len + good.len <= sizeof f.bytes);
    put16(f.bytes + f.eocd + 20, (uint16_t)good.len);
    memcpy(f.bytes + prefix_len, good.bytes, good.len);
    put32(f.bytes + prefix_len + good.central[0] + 42,
          (uint32_t)(prefix_len + good.local[0]));
    put32(f.bytes + prefix_len + good.eocd + 16,
          (uint32_t)(prefix_len + good.central[0]));
    CHECK(save_file(zip, f.bytes, prefix_len + good.len));
    CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
    CHECK(read_is(&vfs, "sample", "abc"));
    rvn_vfs_destroy(&vfs);

    for (uint16_t count = 1; count <= 2; ++count) {
      const struct fixture *inner = count == 1 ? &duplicate_zip : &child;
      char placeholder[sizeof inner->bytes];
      CHECK(inner->len < sizeof placeholder);
      memset(placeholder, 'x', inner->len);
      placeholder[inner->len] = '\0';
      const struct fixture_entry outer[] = {
        {"nested.zip", placeholder, 0, 0}, {"NESTED.ZIP", "x", 0, 0}
      };
      make_zip(&f, outer, count);
      size_t inner_off = f.local[0] + 30 + strlen(outer[0].name);
      uint8_t *payload = f.bytes + inner_off;
      memcpy(payload, inner->bytes, inner->len);
      for (size_t k = 0; k < (count == 1 ? 2u : 1u); ++k)
        put32(payload + inner->central[k] + 42, (uint32_t)(inner_off + inner->local[k]));
      put32(payload + inner->eocd + 16, (uint32_t)(inner_off + inner->central[0]));
      put16(payload + inner->eocd + 20, (uint16_t)(f.len - inner_off - inner->len));
      uint32_t payload_crc = fixture_crc32_bytes(payload, inner->len);
      put32(f.bytes + f.local[0] + 14, payload_crc);
      put32(f.bytes + f.central[0] + 16, payload_crc);

      CHECK(save_file(zip, f.bytes, f.len));
      if (count == 1) {
        struct rvn_vfs_entry_info info;
        CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
        CHECK(rvn_vfs_stat(&vfs, "nested.zip", &info) == RVN_VFS_OK);
        CHECK(info.size == inner->len);
        CHECK(read_result(&vfs, "dup", 100) == RVN_VFS_ERR_NOT_FOUND);
      } else {
        CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_ERR_AMBIGUOUS);
        CHECK(vfs.mount_count == 0);
      }
      rvn_vfs_destroy(&vfs);
    }
  }

  {
    enum { dummy_cds = 600, dummy_eocds = 450, local_size = 30,
           cd_size = 46, eocd_size = 22, name_size = 3, dsig_size = 6 };
    struct fixture entry_zip, inner, mid, outer, empty;
    make_zip(&entry_zip, &(const struct fixture_entry){"000", "", 0, 0}, 1);
    make_zip(&inner, &(const struct fixture_entry){"child", "ok", 0, 0}, 1);
    make_zip(&mid, &(const struct fixture_entry){"mid.zip", "", 0, 0}, 1);
    make_zip(&outer, &(const struct fixture_entry){"outer.zip", "", 0, 0}, 1);
    make_zip(&empty, NULL, 0);

    const size_t dummy_locals_len = dummy_cds * (local_size + name_size);
    const size_t dummy_cd_len = dummy_cds * (cd_size + name_size);
    const size_t dummy_len = dummy_locals_len + dummy_cd_len + dummy_eocds * eocd_size;

    for (size_t variant = 0; variant < 3; ++variant) {
      const int prefix = variant == 0;
      const int signed_empty = variant == 2;
      const size_t outer_off = prefix ? dummy_len : 0;
      const size_t mid_off = outer_off + outer.central[0];
      const size_t inner_off = signed_empty ? dsig_size : mid_off + mid.central[0];
      const size_t inner_end = inner_off + inner.len;
      const size_t dummy_off = prefix ? 0 : inner_end;
      const size_t cd_start = dummy_off + dummy_locals_len;
      const size_t eocd_start = cd_start + dummy_cd_len;
      const size_t payload_end = inner_end + (prefix ? 0 : dummy_len);
      const size_t outer_cd = payload_end + mid.len - mid.central[0];
      const size_t good_off = payload_end + empty.len;
      const size_t len = signed_empty ? good_off + good.len :
        outer_cd + outer.len - outer.central[0];
      CHECK(len - eocd_size <= UINT16_MAX);
      uint8_t *bytes = calloc(len, 1);
      CHECK(bytes);

      /* A different base keeps the post-child probes out of the child's cache. */
      const size_t dummy_base = prefix ? 0 : 1;
      for (size_t k = 0; k < dummy_cds; ++k) {
        size_t local_off = dummy_off + k * (local_size + name_size);
        uint8_t *local = bytes + local_off;
        uint8_t *central = bytes + cd_start + k * (cd_size + name_size);
        char name[name_size + 1];
        CHECK(snprintf(name, sizeof name, "%03u", (unsigned)k) == name_size);
        memcpy(local, entry_zip.bytes, local_size);
        memcpy(local + local_size, name, name_size);
        memcpy(central, entry_zip.bytes + entry_zip.central[0], cd_size);
        memcpy(central + cd_size, name, name_size);
        put32(central + 42, (uint32_t)(local_off - dummy_base));
      }
      put32(bytes + eocd_start - cd_size - name_size, 0);
      for (size_t k = 0; k < dummy_eocds; ++k) {
        size_t off = eocd_start + k * eocd_size;
        uint8_t *eocd = bytes + off;
        put32(eocd, 0x06054b50u);
        put16(eocd + 8, dummy_cds);
        put16(eocd + 10, dummy_cds);
        put32(eocd + 12, (uint32_t)(off - cd_start));
        put32(eocd + 16, (uint32_t)(cd_start - dummy_base));
        put16(eocd + 20, (uint16_t)(len - off - eocd_size));
      }

      uint8_t *child_bytes = bytes + inner_off;
      memcpy(child_bytes, inner.bytes, inner.len);
      put32(child_bytes + inner.central[0] + 42, (uint32_t)(inner_off + inner.local[0]));
      put32(child_bytes + inner.eocd + 16, (uint32_t)(inner_off + inner.central[0]));
      put16(child_bytes + inner.eocd + 20, (uint16_t)(len - inner_end));

      if (signed_empty) {
        /* The signature encloses the child and decoys. Its comment holds good. */
        put32(bytes, 0x05054b50u);
        put16(bytes + 4, (uint16_t)(payload_end - dsig_size));
        memcpy(bytes + payload_end, empty.bytes, empty.len);
        uint8_t *eocd = bytes + payload_end + empty.eocd;
        put32(eocd + 12, (uint32_t)payload_end);
        put16(eocd + 20, (uint16_t)good.len);
        memcpy(bytes + good_off, good.bytes, good.len);
        put32(bytes + good_off + good.central[0] + 42,
              (uint32_t)(good_off + good.local[0]));
        put32(bytes + good_off + good.eocd + 16, (uint32_t)(good_off + good.central[0]));
      } else {
        /* Finish the mid archive before checksumming it as an outer member. */
        const struct {
          const struct fixture *zip;
          size_t local_off, cd_off;
        } wrappers[] = {
          {&mid, mid_off, payload_end}, {&outer, outer_off, outer_cd}
        };
        for (size_t k = 0; k < sizeof wrappers / sizeof wrappers[0]; ++k) {
          const struct fixture *wrapper = wrappers[k].zip;
          size_t header_len = wrapper->central[0];
          size_t local_off = wrappers[k].local_off;
          size_t cd_off = wrappers[k].cd_off;
          uint8_t *local = bytes + local_off;
          uint8_t *central = bytes + cd_off;
          uint8_t *eocd = central + (wrapper->eocd - header_len);
          size_t payload_len = cd_off - local_off - header_len;
          memcpy(local, wrapper->bytes, header_len);
          memcpy(central, wrapper->bytes + header_len, wrapper->len - header_len);
          uint32_t payload_crc = fixture_crc32_bytes(local + header_len, payload_len);
          put32(local + 14, payload_crc);
          put32(local + 18, (uint32_t)payload_len);
          put32(local + 22, (uint32_t)payload_len);
          put32(central + 16, payload_crc);
          put32(central + 20, (uint32_t)payload_len);
          put32(central + 24, (uint32_t)payload_len);
          put32(central + 42, (uint32_t)local_off);
          put32(eocd + 16, (uint32_t)cd_off);
          put16(eocd + 20, (uint16_t)(bytes + len - (eocd + eocd_size)));
        }
      }

      int saved = save_file(zip, bytes, len);
      free(bytes);
      CHECK(saved);
      if (signed_empty) {
        CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_ERR_FORMAT);
        CHECK(vfs.mount_count == 0);
      } else {
        struct rvn_vfs_entry_info info;
        CHECK(rvn_vfs_mount_zip(&vfs, zip) == RVN_VFS_OK);
        CHECK(rvn_vfs_stat(&vfs, "outer.zip", &info) == RVN_VFS_OK);
        CHECK(info.size == outer_cd - mid_off);
        CHECK(read_result(&vfs, "mid.zip", 100) == RVN_VFS_ERR_NOT_FOUND);
        CHECK(read_result(&vfs, "child", 100) == RVN_VFS_ERR_NOT_FOUND);
      }
      rvn_vfs_destroy(&vfs);
    }
  }
  return 0;
}

static int owner_zip_reads(const char *path, size_t *checked)
{
  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
  struct rvn_vfs_entry_info *entries = NULL;
  size_t count = 0;
  enum rvn_vfs_err err = rvn_vfs_mount_zip(&vfs, path);
  if (err == RVN_VFS_OK)
    err = rvn_vfs_list(&vfs, ".", &entries, &count);
  for (size_t i = 0; err == RVN_VFS_OK && i < count; ++i) {
    uint8_t *buf = NULL;
    size_t size = 0;
    err = rvn_vfs_read(&vfs, entries[i].path, RVN_VFS_HARD_MAX_READ, &buf, &size);
    if (err == RVN_VFS_OK) {
      if (!buf || size != entries[i].size)
        err = RVN_VFS_ERR_FORMAT;
      free(buf);
    }
    if (err != RVN_VFS_OK)
      fprintf(stderr, "%s / %s: %s\n", path, entries[i].path, rvn_vfs_strerror(err));
    else
      ++*checked;
  }
  free(entries);
  rvn_vfs_destroy(&vfs);
  return err != RVN_VFS_OK;
}

static int owner_corpus(const char *root)
{
  const char *sources[] = {
    "imagery.rvi", "resources.rvr", "Modules/Ahkuilon.rvm", "Modules/Deathmatch1.rvm",
    "Modules/Deathmatch2.rvm", "Modules/Deathmatch3.rvm", "Modules/Deathmatch4.rvm",
    "Modules/Deathmatch5.rvm", "Modules/Deathmatch6.rvm", "Modules/Deathmatch6", "Modules/Demo"
  };
  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
  int failed = 0;
  size_t checked = 0;
  for (size_t i = 0; i < sizeof sources / sizeof *sources; ++i) {
    char path[4096];
    if (!join(path, sizeof path, root, sources[i])) {
      failed = 1;
      break;
    }
    enum rvn_vfs_err err = i < 9 ? rvn_vfs_mount_zip(&vfs, path) :
      rvn_vfs_mount_dir(&vfs, path);
    if (err != RVN_VFS_OK) {
      fprintf(stderr, "%s: %s\n", sources[i], rvn_vfs_strerror(err));
      failed = 1;
      break;
    }
    if (i < 9 && owner_zip_reads(path, &checked)) {
      failed = 1;
      break;
    }
  }
  struct rvn_vfs_entry_info *entries = NULL;
  size_t count = 0;
  if (!failed) {
    enum rvn_vfs_err err = rvn_vfs_list(&vfs, ".", &entries, &count);
    failed = err != RVN_VFS_OK || !count;
    for (size_t i = 0; !failed && i < count; ++i) {
      struct rvn_vfs_entry_info info;
      const struct rvn_vfs_entry_info *item = &entries[i];
      err = rvn_vfs_stat(&vfs, item->path, &info);
      failed = err != RVN_VFS_OK || info.size != item->size ||
        info.mount_index != item->mount_index || info.is_zip != item->is_zip;
    }
    fprintf(stderr, "Owner VFS: %u mounts, %zu visible files, %zu ZIP members verified\n",
            vfs.mount_count, count, checked);
  }
  free(entries);
  rvn_vfs_destroy(&vfs);
  return failed;
}

#else
static int unsupported_without_opath(const char *root, struct rvn_vfs *vfs)
{
  CHECK(!strcmp(rvn_vfs_component(), "vfs"));
  for (int i = RVN_VFS_OK; i <= RVN_VFS_ERR_OOM; ++i)
    CHECK(strcmp(rvn_vfs_strerror(i), "unknown VFS error"));

  char path[4096];
  CHECK(join(path, sizeof path, root, "item"));
  CHECK(save_file(path, "override", 8));
  CHECK(rvn_vfs_mount_dir(vfs, root) == RVN_VFS_OK);
  struct rvn_vfs_entry_info info;
  CHECK(rvn_vfs_stat(vfs, "item", &info) == RVN_VFS_OK && info.size == 8);
  const char *paths[] = {"item"};
  CHECK(list_is(vfs, "", paths, 1));

  CHECK(join(path, sizeof path, root, "empty.zip"));
  CHECK(save_file(path, "", 0));
  size_t mount_count = vfs->mount_count;
  CHECK(rvn_vfs_mount_zip(vfs, path) == RVN_VFS_ERR_UNSUPPORTED);
  CHECK(rvn_vfs_mount_zip_under(vfs, root, "empty.zip") == RVN_VFS_ERR_UNSUPPORTED);
  CHECK(rvn_vfs_mount_dir_under(vfs, root, "sub") == RVN_VFS_ERR_UNSUPPORTED);
  CHECK(vfs->mount_count == mount_count);
  CHECK(read_result(vfs, "item", 100) == RVN_VFS_ERR_UNSUPPORTED);
  return 0;
}
#endif

static int remove_entry(const char *path, const struct stat *st, int type,
                        struct FTW *walk)
{
  (void)st;
  (void)type;
  (void)walk;
  return remove(path);
}

#ifndef RVN_TEST_TMP_DIR
#define RVN_TEST_TMP_DIR "/var/tmp/tmp_vfs"
#endif

int main(void)
{
  char root[] = RVN_TEST_TMP_DIR "-XXXXXX";
  CHECK(mkdtemp(root));
  struct rvn_vfs vfs;
  rvn_vfs_init(&vfs);
#ifdef O_PATH
  int failed = zip_directories(root, &vfs) || overlays(root, &vfs) ||
               mount_under_tests(root) || malformed(root);
#else
  int failed = unsupported_without_opath(root, &vfs);
#endif
  rvn_vfs_destroy(&vfs);
  CHECK(!nftw(root, remove_entry, 20, FTW_DEPTH | FTW_PHYS));
#ifdef O_PATH
  const char *owner = getenv("RVN_OWNER_DIR");
  return failed || (owner && *owner && owner_corpus(owner));
#else
  return failed;
#endif
}
