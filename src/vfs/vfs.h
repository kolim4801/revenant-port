/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RVN_VFS_H
#define RVN_VFS_H

#include <stddef.h>
#include <stdint.h>

#define RVN_VFS_MAX_PATH 256u
#define RVN_VFS_MAX_MOUNTS 32u
#define RVN_VFS_MAX_ENTRIES_PER_MOUNT 65536u
#define RVN_VFS_HARD_MAX_READ (64u * 1024u * 1024u)
#define RVN_VFS_MAX_DIR_DEPTH 16u

enum rvn_vfs_err {
  RVN_VFS_OK = 0,
  RVN_VFS_ERR_ARG,
  RVN_VFS_ERR_IO,
  RVN_VFS_ERR_NOT_FOUND,
  RVN_VFS_ERR_FORMAT,
  RVN_VFS_ERR_UNSUPPORTED,
  RVN_VFS_ERR_PATH,
  RVN_VFS_ERR_AMBIGUOUS,
  RVN_VFS_ERR_LIMIT,
  RVN_VFS_ERR_OOM
};

struct rvn_vfs_mount;
struct rvn_vfs {
  struct rvn_vfs_mount *mounts[RVN_VFS_MAX_MOUNTS];
  uint32_t mount_count;
};

struct rvn_vfs_entry_info {
  const char *path;
  uint64_t size;
  uint32_t mount_index;
  int is_zip;
};

const char *rvn_vfs_component(void);
const char *rvn_vfs_strerror(enum rvn_vfs_err err);
void rvn_vfs_init(struct rvn_vfs *vfs);
void rvn_vfs_destroy(struct rvn_vfs *vfs);
enum rvn_vfs_err rvn_vfs_mount_zip(struct rvn_vfs *vfs, const char *zip_path);
enum rvn_vfs_err rvn_vfs_mount_dir(struct rvn_vfs *vfs, const char *dir_path);
/* Mount an archive or directory located at rel_path strictly under root_dir
 * using kernel-enforced beneath-root path resolution (Linux openat2) with
 * symlink rejection in rel_path. Return RVN_VFS_ERR_UNSUPPORTED where this
 * resolution is unavailable. */
enum rvn_vfs_err rvn_vfs_mount_zip_under(struct rvn_vfs *vfs,
                                         const char *root_dir,
                                         const char *rel_path);
enum rvn_vfs_err rvn_vfs_mount_dir_under(struct rvn_vfs *vfs,
                                         const char *root_dir,
                                         const char *rel_path);
enum rvn_vfs_err rvn_vfs_stat(const struct rvn_vfs *vfs, const char *rel_path,
                              struct rvn_vfs_entry_info *out);
/* A zero byte budget permits empty files. Free a successful buffer with free(). */
enum rvn_vfs_err rvn_vfs_read(const struct rvn_vfs *vfs, const char *rel_path,
                              size_t max_bytes, uint8_t **out_buf, size_t *out_len);
/* Free the result array with free(). Paths belong to the VFS until destroy. */
enum rvn_vfs_err rvn_vfs_list(const struct rvn_vfs *vfs, const char *prefix,
                              struct rvn_vfs_entry_info **out_entries,
                              size_t *out_count);

#endif /* RVN_VFS_H */
