#pragma once

#include "fs/dirent.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

constexpr int EXT2_NAME_MAX = 255;

typedef bool (*ext2_read_fn)(void *ctx, uint64_t offset, void *dst, uint32_t len);
typedef bool (*ext2_write_fn)(void *ctx, uint64_t offset, const void *src, uint32_t len);

struct __attribute__((aligned(8))) ext2_node {
  uint32_t ino;
  uint16_t mode;
  uint16_t links_count;
  uint16_t uid;
  uint16_t gid;
  uint32_t size;
  uint32_t atime;
  uint32_t ctime;
  uint32_t mtime;
  uint32_t sectors_count;
  uint32_t blocks[15];
  uint32_t xattr_block;
};

struct ext2_dir_cache;

struct ext2_fs {
  struct ext2_dir_cache *dir_cache;
  void (*inode_freed)(uint32_t ino);
  ext2_read_fn read;
  ext2_write_fn write;
  bool (*flush_device)(void *ctx);
  void *ctx;
  bool dirent_filetype;
  bool ext2plus;
  bool ext2plus_store_valid;
  uint32_t block_size;
  uint32_t inodes_per_group;
  uint32_t blocks_per_group;
  uint32_t inode_size;
  uint32_t first_data_block;
  uint32_t group_count;
  uint32_t inode_count;
  uint32_t block_count;
  uint32_t next_alloc_block;
  uint32_t first_ino;
  uint32_t next_alloc_inode;
  uint32_t ext2plus_store_ino;
  uint32_t ext2plus_base_ino;
  uint32_t ext2plus_capacity;
  uint32_t ext2plus_next_index;
  uint32_t ext2plus_free_head;
  uint32_t ext2plus_free_count;
  uint32_t ext2plus_chunk_size;
  uint32_t ext2plus_static_inodes_used;
  struct ext2_node ext2plus_store;
};

struct ext2_info {
  uint32_t block_size;
  uint32_t block_count;
  uint32_t free_blocks;
  uint32_t inode_count;
  uint32_t free_inodes;
};

struct ext2_stats {
  uint64_t lookup_count;
  uint64_t lstat_count;
  uint64_t lookup_child_count;
  uint64_t dir_iter_count;
  uint64_t block_cache_hits;
  uint64_t block_cache_misses;
  uint64_t block_cache_writes;
  uint64_t block_cache_flushes;
  uint64_t disk_reads, sectors_read, sectors_written;
};

constexpr uint32_t EXT2_ROOT_INO = 2;

bool ext2_mount(struct ext2_fs *fs, ext2_read_fn read, void *ctx);
bool ext2_mount_rw(struct ext2_fs *fs, ext2_read_fn read, ext2_write_fn write, void *ctx);
void ext2_set_now(uint32_t epoch_sec);
bool ext2_locate_entry_from(struct ext2_fs *fs, uint32_t root, const char *path, uint32_t ino,
                            struct vfs_entry_name *name);
static inline bool ext2_locate_entry(struct ext2_fs *fs, const char *path, uint32_t ino, struct vfs_entry_name *name) {
  return ext2_locate_entry_from(fs, EXT2_ROOT_INO, path, ino, name);
}
const char *ext2_dir_path(struct ext2_fs *fs, uint32_t root, uint32_t ino, char *buf, size_t cap);
bool ext2_lookup_from(struct ext2_fs *fs, uint32_t root, const char *path, struct ext2_node *out);
static inline bool ext2_lookup(struct ext2_fs *fs, const char *path, struct ext2_node *out) {
  return ext2_lookup_from(fs, EXT2_ROOT_INO, path, out);
}
bool ext2_lstat_from(struct ext2_fs *fs, uint32_t root, const char *path, struct ext2_node *out);
static inline bool ext2_lstat(struct ext2_fs *fs, const char *path, struct ext2_node *out) {
  return ext2_lstat_from(fs, EXT2_ROOT_INO, path, out);
}
bool ext2_inode(struct ext2_fs *fs, uint32_t ino, struct ext2_node *out);
int64_t ext2_seek_extent(struct ext2_fs *fs, const struct ext2_node *node, uint64_t off, bool data);
bool ext2_read_file(struct ext2_fs *fs, const struct ext2_node *node, uint64_t off, void *dst, uint32_t len,
                    uint32_t *read_out);
int64_t ext2_writeback_file(struct ext2_fs *fs, struct ext2_node *node, uint64_t off, const void *src, size_t len);
int64_t ext2_write_file(struct ext2_fs *fs, struct ext2_node *node, uint64_t off, const void *src, uint64_t len);
bool ext2_truncate(struct ext2_fs *fs, struct ext2_node *node, uint64_t size);
int ext2_mknod_from(struct ext2_fs *fs, uint32_t root, const char *path, uint16_t mode, struct ext2_node *out);
static inline int ext2_mknod(struct ext2_fs *fs, const char *path, uint16_t mode, struct ext2_node *out) {
  return ext2_mknod_from(fs, EXT2_ROOT_INO, path, mode, out);
}
bool ext2_create_from(struct ext2_fs *fs, uint32_t root, const char *path, bool dir, uint16_t mode,
                      struct ext2_node *out);
static inline bool ext2_create(struct ext2_fs *fs, const char *path, bool dir, uint16_t mode, struct ext2_node *out) {
  return ext2_create_from(fs, EXT2_ROOT_INO, path, dir, mode, out);
}
bool ext2_tmpfile(struct ext2_fs *fs, uint16_t mode, uint32_t uid, uint32_t gid, bool linkable, struct ext2_node *out);
bool ext2_retain_inode(struct ext2_fs *fs, uint32_t ino);
void ext2_release_inode(struct ext2_fs *fs, uint32_t ino);
bool ext2_link_inode_from(struct ext2_fs *fs, uint32_t root, uint32_t ino, const char *new_path);
static inline bool ext2_link_inode(struct ext2_fs *fs, uint32_t ino, const char *new_path) {
  return ext2_link_inode_from(fs, EXT2_ROOT_INO, ino, new_path);
}
bool ext2_link(struct ext2_fs *fs, const char *old_path, const char *new_path);
bool ext2_symlink_from(struct ext2_fs *fs, uint32_t root, const char *target, const char *link_path);
static inline bool ext2_symlink(struct ext2_fs *fs, const char *target, const char *link_path) {
  return ext2_symlink_from(fs, EXT2_ROOT_INO, target, link_path);
}
bool ext2_readlink_node(struct ext2_fs *fs, const struct ext2_node *node, char *out, size_t cap, size_t *len_out);
bool ext2_readlink(struct ext2_fs *fs, const char *path, char *out, size_t cap, size_t *len_out);
bool ext2_set_times(struct ext2_fs *fs, uint32_t ino, uint32_t atime, uint32_t mtime);
bool ext2_chmod_node(struct ext2_fs *fs, const struct ext2_node *node, uint32_t mode);
bool ext2_chown_node(struct ext2_fs *fs, const struct ext2_node *node, uint32_t uid, uint32_t gid);
int ext2_remove_from(struct ext2_fs *fs, uint32_t root, const char *path);
static inline int ext2_remove(struct ext2_fs *fs, const char *path) {
  return ext2_remove_from(fs, EXT2_ROOT_INO, path);
}
static inline bool ext2_unlink(struct ext2_fs *fs, const char *path) {
  return ext2_remove(fs, path) == 0;
}
int ext2_renameat_from(struct ext2_fs *fs, uint32_t root, const char *old_path, const char *new_path, bool noreplace);
static inline int ext2_renameat(struct ext2_fs *fs, const char *old_path, const char *new_path, bool noreplace) {
  return ext2_renameat_from(fs, EXT2_ROOT_INO, old_path, new_path, noreplace);
}
static inline bool ext2_rename(struct ext2_fs *fs, const char *old_path, const char *new_path) {
  return ext2_renameat(fs, old_path, new_path, false) == 0;
}
int ext2_next_dirent(struct ext2_fs *fs, const struct ext2_node *dir, uint64_t *cursor, struct vfs_dirent *out);
bool ext2_is_dir(const struct ext2_node *node);
bool ext2_is_regular(const struct ext2_node *node);
bool ext2_is_symlink(const struct ext2_node *node);
bool ext2_info(struct ext2_fs *fs, struct ext2_info *out);
bool ext2_shutdown(struct ext2_fs *fs);
bool ext2_flush(struct ext2_fs *fs);
bool ext2_drop_cache(struct ext2_fs *fs);
uint64_t ext2_cache_used_pages(void);
struct ext2_stats ext2_get_stats(void);
int ext2_fallocate(struct ext2_fs *fs, struct ext2_node *node, uint64_t start, uint64_t end, bool keep, bool punch);

int ext2_xattr_block(struct ext2_fs *fs, uint32_t ino, void *block, bool store);
