#include "fs/ext2.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/clonefile.h>
#endif

constexpr int LINUX_ENOTEMPTY = 39;

enum {
  EXT2_SUPER_OFFSET = 1024,
  EXT2_FEATURE_INCOMPAT_OFFSET = EXT2_SUPER_OFFSET + 96,
  EXT2_INCOMPAT_SPORE_EXT2PLUS = 0x80000000u,
  EXT2PLUS_MAGIC = 0x4e495053u,
  EXT2PLUS_VERSION = 1,
  EXT2PLUS_BASE_INO = 0x40000000u,
  EXT2PLUS_CHUNK_INODES = 256,
  EXT2PLUS_FREE_NONE = UINT32_MAX,
};

struct ext2plus_header {
  uint32_t magic;
  uint32_t version;
  uint32_t header_size;
  uint32_t inode_size;
  uint32_t base_ino;
  uint32_t capacity;
  uint32_t next_index;
  uint32_t free_head;
  uint32_t free_count;
  uint32_t chunk_size;
  uint32_t static_inodes_used;
  uint32_t reserved[5];
};

static bool file_read(void *ctx, uint64_t offset, void *dst, uint32_t len) {
  FILE *f = ctx;
  if (fseek(f, (long)offset, SEEK_SET) != 0) { return false; }
  return fread(dst, 1, len, f) == len;
}

static bool file_write(void *ctx, uint64_t offset, const void *src, uint32_t len) {
  FILE *f = ctx;
  if (fseek(f, (long)offset, SEEK_SET) != 0) { return false; }
  return fwrite(src, 1, len, f) == len && fflush(f) == 0;
}

struct retry_io {
  FILE *file;
  unsigned failed_writes;
  uint64_t unreadable_offset;
};

static bool retry_read(void *ctx, uint64_t offset, void *dst, uint32_t len) {
  struct retry_io *io = ctx;
  if (io->unreadable_offset != 0 && offset == io->unreadable_offset) { return false; }
  return file_read(io->file, offset, dst, len);
}

static bool retry_write(void *ctx, uint64_t offset, const void *src, uint32_t len) {
  struct retry_io *io = ctx;
  if (io->failed_writes != 0) {
    --io->failed_writes;
    return false;
  }
  return file_write(io->file, offset, src, len);
}

static void copy_file(const char *src_path, const char *dst_path) {
#if defined(__APPLE__)
  if (clonefile(src_path, dst_path, 0) == 0) { return; }
#endif
  int src = open(src_path, O_RDONLY);
  assert(src >= 0);
  struct stat st;
  assert(fstat(src, &st) == 0);
  int dst = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  assert(dst >= 0);
  unsigned char buf[65536];
  off_t copied = 0;
  while (copied < st.st_size) {
    size_t want = (size_t)(st.st_size - copied);
    if (want > sizeof(buf)) { want = sizeof(buf); }
    ssize_t n = read(src, buf, want);
    assert(n > 0);
    bool zero = true;
    for (ssize_t i = 0; i < n; ++i) {
      if (buf[i] != 0) {
        zero = false;
        break;
      }
    }
    if (zero) {
      assert(lseek(dst, n, SEEK_CUR) >= 0);
    } else {
      ssize_t written = 0;
      while (written < n) {
        ssize_t chunk = write(dst, buf + written, (size_t)(n - written));
        assert(chunk > 0);
        written += chunk;
      }
    }
    copied += n;
  }
  assert(ftruncate(dst, st.st_size) == 0);
  assert(close(src) == 0);
  assert(close(dst) == 0);
}

static void assert_readlink(struct ext2_fs *fs, const char *path, const char *want) {
  char got[128];
  size_t len = 0;
  assert(ext2_readlink(fs, path, got, sizeof(got), &len));
  assert(len == strlen(want));
  assert(strcmp(got, want) == 0);
}

static uint32_t read_le32(const uint8_t bytes[4]) {
  return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static void write_le32(uint8_t bytes[4], uint32_t value) {
  bytes[0] = (uint8_t)value;
  bytes[1] = (uint8_t)(value >> 8);
  bytes[2] = (uint8_t)(value >> 16);
  bytes[3] = (uint8_t)(value >> 24);
}

static void set_ext2plus_feature(const char *path) {
  FILE *f = fopen(path, "r+b");
  assert(f != NULL);
  assert(fseek(f, EXT2_FEATURE_INCOMPAT_OFFSET, SEEK_SET) == 0);
  uint8_t bytes[4];
  assert(fread(bytes, 1, sizeof(bytes), f) == sizeof(bytes));
  write_le32(bytes, read_le32(bytes) | EXT2_INCOMPAT_SPORE_EXT2PLUS);
  assert(fseek(f, EXT2_FEATURE_INCOMPAT_OFFSET, SEEK_SET) == 0);
  assert(fwrite(bytes, 1, sizeof(bytes), f) == sizeof(bytes));
  assert(fclose(f) == 0);
}

static void write_ext2plus_seed(const char *root_dir) {
  char path[256];
  snprintf(path, sizeof(path), "%s/.spore-inodes", root_dir);
  FILE *f = fopen(path, "wb");
  assert(f != NULL);
  uint8_t block[4096] = {0};
  struct ext2plus_header hdr = {
    .magic = EXT2PLUS_MAGIC,
    .version = EXT2PLUS_VERSION,
    .header_size = sizeof(hdr),
    .inode_size = 256,
    .base_ino = EXT2PLUS_BASE_INO,
    .free_head = EXT2PLUS_FREE_NONE,
    .chunk_size = EXT2PLUS_CHUNK_INODES,
  };
  memcpy(block, &hdr, sizeof(hdr));
  assert(fwrite(block, 1, sizeof(block), f) == sizeof(block));
  assert(fclose(f) == 0);
}

static void make_ext2_image(char *path, size_t path_cap, uint32_t block_size, uint32_t blocks,
                            uint32_t blocks_per_group) {
  snprintf(path, path_cap, "/tmp/spore-ext2-fresh-%ld.img", (long)getpid());
  unlink(path);
  char cmd[512];
  if (blocks_per_group != 0) {
    snprintf(cmd, sizeof(cmd), "mke2fs -q -t ext2 -b %u -g %u %s %u", block_size, blocks_per_group, path, blocks);
  } else {
    snprintf(cmd, sizeof(cmd), "mke2fs -q -t ext2 -b %u %s %u", block_size, path, blocks);
  }
  assert(system(cmd) == 0);
}

static void make_ext2plus_image(char *path, size_t path_cap) {
  char root_dir[256];
  snprintf(root_dir, sizeof(root_dir), "/tmp/spore-ext2plus-root-%ld", (long)getpid());
  assert(mkdir(root_dir, 0700) == 0);
  write_ext2plus_seed(root_dir);
  snprintf(path, path_cap, "/tmp/spore-ext2plus-%ld.img", (long)getpid());
  unlink(path);
  char cmd[512];
  snprintf(cmd, sizeof(cmd), "mke2fs -q -t ext2 -b 4096 -N 32 -d %s %s 2048", root_dir, path);
  assert(system(cmd) == 0);
  set_ext2plus_feature(path);
  char seed_path[256];
  snprintf(seed_path, sizeof(seed_path), "%s/.spore-inodes", root_dir);
  assert(remove(seed_path) == 0);
  assert(rmdir(root_dir) == 0);
}

static void test_directory_moves(struct ext2_fs *fs) {
  struct ext2_node from, to, tree, file, found;
  assert(ext2_create(fs, "/from", true, 0755, &from));
  assert(ext2_create(fs, "/to", true, 0755, &to));
  assert(ext2_create(fs, "/from/tree", true, 0755, &tree));
  assert(ext2_create(fs, "/from/tree/child", false, 0600, &file));
  assert(ext2_create(fs, "/to/target", true, 0755, NULL));
  assert(ext2_renameat(fs, "/from/tree", "/to/target", true) == -17);
  assert(ext2_renameat(fs, "/from", "/from/tree/loop", false) == -22);
  assert(ext2_rename(fs, "/from/tree", "/to/target"));
  assert(ext2_drop_cache(fs));
  assert(!ext2_lookup(fs, "/from/tree", &found));
  assert(ext2_lookup(fs, "/to/target/child", &found) && found.ino == file.ino);
  assert(ext2_lookup(fs, "/to/target/..", &found) && found.ino == to.ino && found.links_count == 3);
  assert(ext2_lookup(fs, "/from", &found) && found.ino == from.ino && found.links_count == 2);
  assert(ext2_create(fs, "/to/empty", true, 0755, NULL));
  assert(ext2_renameat(fs, "/to/empty", "/to/target", false) == -LINUX_ENOTEMPTY);
  assert(ext2_rename(fs, "/to/target", "/to/empty"));
  assert(ext2_lookup(fs, "/to", &found) && found.links_count == 3);
  assert(ext2_lookup(fs, "/to/empty", &found) && found.ino == tree.ino);
}

static void test_block_group_boundary(uint32_t block_size, uint32_t image_blocks, uint32_t blocks_per_group,
                                      uint32_t write_blocks) {
  char path[256];
  make_ext2_image(path, sizeof(path), block_size, image_blocks, blocks_per_group);
  FILE *f = fopen(path, "r+b");
  assert(f != NULL);

  struct ext2_fs fs;
  assert(ext2_mount_rw(&fs, file_read, file_write, f));
  assert(fs.block_size == block_size);
  test_directory_moves(&fs);

  struct ext2_node node;
  assert(ext2_create(&fs, "/group-cross.bin", false, 0755, &node));

  uint8_t block[4096];
  assert(block_size <= sizeof(block));
  for (uint32_t i = 0; i < write_blocks; ++i) {
    memset(block, (int)(i & 0xffu), block_size);
    assert(ext2_write_file(&fs, &node, (uint64_t)i * block_size, block, block_size) == (int64_t)block_size);
  }

  struct ext2_node fresh;
  assert(ext2_lookup(&fs, "/group-cross.bin", &fresh));
  assert(fresh.size == write_blocks * block_size);

  uint8_t got[4096];
  uint32_t read = 0;
  assert(ext2_read_file(&fs, &fresh, 100u * block_size, got, block_size, &read));
  assert(read == block_size);
  for (size_t i = 0; i < block_size; ++i) {
    assert(got[i] == (uint8_t)100);
  }

  uint32_t late_block = write_blocks - 200;
  assert(ext2_read_file(&fs, &fresh, (uint64_t)late_block * block_size, got, block_size, &read));
  assert(read == block_size);
  for (size_t i = 0; i < block_size; ++i) {
    assert(got[i] == (uint8_t)(late_block & 0xffu));
  }

  uint64_t offset = (800ull << 20) + block_size - 2;
  assert(ext2_write_file(&fs, &node, offset, "edge", 4) == 4);
  assert(ext2_drop_cache(&fs));
  assert(ext2_lookup(&fs, "/group-cross.bin", &fresh));
  assert(ext2_read_file(&fs, &fresh, offset - 1, got, 5, &read));
  assert(read == 5 && memcmp(got, "\0edge", 5) == 0);

  struct ext2_info full, trimmed;
  assert(ext2_info(&fs, &full));
  uint32_t keep = 13 * block_size + 1;
  assert(ext2_truncate(&fs, &fresh, keep));
  assert(ext2_info(&fs, &trimmed));
  assert(trimmed.free_blocks > full.free_blocks + write_blocks - 16);
  assert(fresh.sectors_count == 15 * (block_size / 512));
  assert(!ext2_truncate(&fs, &fresh, (uint64_t)UINT32_MAX + 1));
  assert(ext2_truncate(&fs, &fresh, offset + 4));
  assert(ext2_drop_cache(&fs));
  assert(ext2_lookup(&fs, "/group-cross.bin", &fresh));
  assert(ext2_read_file(&fs, &fresh, keep - 1, got, 2, &read));
  assert(read == 2 && got[0] == 13 && got[1] == 0);
  assert(ext2_read_file(&fs, &fresh, offset, got, 4, &read));
  assert(read == 4 && memcmp(got, "\0\0\0\0", 4) == 0);
  assert(ext2_info(&fs, &full) && full.free_blocks == trimmed.free_blocks);

  assert(ext2_drop_cache(&fs));
  assert(fclose(f) == 0);
  char check[384];
  snprintf(check, sizeof(check), "e2fsck -fn %s > /dev/null", path);
  assert(system(check) == 0);
  assert(remove(path) == 0);
}

static void test_full_disk_short_write(void) {
  char path[256];
  make_ext2_image(path, sizeof(path), 1024, 1024, 0);
  FILE *f = fopen(path, "r+b");
  assert(f);
  struct ext2_fs fs;
  struct ext2_node node;
  assert(ext2_mount_rw(&fs, file_read, file_write, f));
  assert(ext2_create(&fs, "/full", false, 0600, &node));
  static uint8_t data[1024 * 1024];
  memset(data, 0x3f, sizeof(data));
  assert(ext2_write_file(&fs, &node, 1234, data, 0) == 0 && node.size == 0);
  int64_t wrote = ext2_write_file(&fs, &node, 0, data, sizeof(data));
  assert(wrote > 0 && wrote < (int64_t)sizeof(data));
  assert(ext2_write_file(&fs, &node, wrote, data, 1024) == -ENOSPC);
  assert(ext2_drop_cache(&fs) && ext2_lookup(&fs, "/full", &node));
  assert(node.size == (uint32_t)wrote);
  uint8_t byte;
  uint32_t count;
  assert(ext2_read_file(&fs, &node, wrote - 1, &byte, 1, &count) && count == 1 && byte == 0x3f);
  assert(ext2_drop_cache(&fs));
  assert(fclose(f) == 0);
  char check[384];
  snprintf(check, sizeof(check), "e2fsck -fn %s > /dev/null", path);
  assert(system(check) == 0);
  assert(remove(path) == 0);
}

static void test_ext2plus_dynamic_inodes(void) {
  char path[256];
  make_ext2plus_image(path, sizeof(path));
  FILE *f = fopen(path, "r+b");
  assert(f != NULL);

  struct ext2_fs fs;
  assert(ext2_mount_rw(&fs, file_read, file_write, f));
  assert(fs.ext2plus);
  struct ext2_node hidden;
  assert(!ext2_lookup(&fs, "/.spore-inodes", &hidden));
  struct ext2_node root;
  assert(ext2_lookup(&fs, "/", &root));
  struct vfs_dirent hidden_ent;
  uint64_t cursor = 0;
  while (ext2_next_dirent(&fs, &root, &cursor, &hidden_ent) == 1) {
    assert(strcmp(hidden_ent.name, ".spore-inodes") != 0);
  }

  struct ext2_info info;
  assert(ext2_info(&fs, &info));
  assert(info.inode_count == 32);
  uint32_t static_budget = (uint32_t)info.free_inodes;
  assert(static_budget > 0 && static_budget <= 32);

  uint32_t first_static_ino = 0;
  for (uint32_t i = 0; i < static_budget; ++i) {
    char name[64];
    snprintf(name, sizeof(name), "/static-%03u", i);
    struct ext2_node node;
    assert(ext2_create(&fs, name, false, 0644, &node));
    assert(node.ino < EXT2PLUS_BASE_INO);
    if (i == 0) { first_static_ino = node.ino; }
  }

  struct ext2_node first;
  assert(ext2_create(&fs, "/first-dynamic", false, 0755, &first));
  assert(first.ino >= EXT2PLUS_BASE_INO);
  const char payload[] = "stored through ext2+\n";
  assert(ext2_write_file(&fs, &first, 0, payload, sizeof(payload) - 1) == (int64_t)(sizeof(payload) - 1));
  assert(ext2_info(&fs, &info));
  assert(info.inode_count == 32 + EXT2PLUS_CHUNK_INODES);

  uint32_t reused_ino = 0;
  for (int i = 0; i < 270; ++i) {
    char name[64];
    snprintf(name, sizeof(name), "/dyn-%03d", i);
    struct ext2_node node;
    assert(ext2_create(&fs, name, false, 0644, &node));
    assert(node.ino >= EXT2PLUS_BASE_INO);
    if (i == 0) { reused_ino = node.ino; }
  }
  assert(ext2_info(&fs, &info));
  assert(info.inode_count == 32 + 2 * EXT2PLUS_CHUNK_INODES);

  assert(ext2_unlink(&fs, "/dyn-000"));
  assert(ext2_flush(&fs));
  struct ext2_node reused;
  assert(ext2_create(&fs, "/reused-dynamic", false, 0644, &reused));
  assert(reused.ino == reused_ino);

  // Small writes keep the inode hot while its directory falls out of the block cache.
  // Mount a copy of only the writes that reached disk, as after an interrupted download.
  for (unsigned i = 0; i < 80; ++i) {
    assert(ext2_write_file(&fs, &reused, (uint64_t)i * fs.block_size, "x", 1) == 1);
  }
  char interrupted[300];
  snprintf(interrupted, sizeof(interrupted), "%s.interrupted", path);
  copy_file(path, interrupted);
  FILE *copy = fopen(interrupted, "rb");
  assert(copy);
  struct ext2_fs snapshot;
  assert(ext2_mount(&snapshot, file_read, copy));
  struct ext2_node visible;
  assert(ext2_lookup(&snapshot, "/reused-dynamic", &visible));
  assert(visible.ino == reused.ino && ext2_is_regular(&visible));
  assert(ext2_drop_cache(&snapshot));
  assert(fclose(copy) == 0);
  assert(remove(interrupted) == 0);

  assert(ext2_drop_cache(&fs));
  assert(fclose(f) == 0);

  f = fopen(path, "rb");
  assert(f != NULL);
  assert(ext2_mount(&fs, file_read, f));
  assert(!ext2_lookup(&fs, "/.spore-inodes", &hidden));
  struct ext2_node fresh;
  assert(ext2_lookup(&fs, "/first-dynamic", &fresh));
  assert(fresh.ino == first.ino);
  char got[sizeof(payload)] = {0};
  uint32_t read = 0;
  assert(ext2_read_file(&fs, &fresh, 0, got, sizeof(payload) - 1, &read));
  assert(read == sizeof(payload) - 1);
  assert(strcmp(got, payload) == 0);
  assert(ext2_lookup(&fs, "/static-000", &fresh));
  assert(fresh.ino == first_static_ino);
  assert(ext2_lookup(&fs, "/reused-dynamic", &fresh));
  assert(fresh.ino == reused_ino);
  assert(ext2_drop_cache(&fs));
  assert(fclose(f) == 0);
  assert(remove(path) == 0);
}

static void test_superblock_counter_coherence(bool ext2plus) {
  char path[256];
  if (ext2plus) {
    make_ext2plus_image(path, sizeof(path));
  } else {
    make_ext2_image(path, sizeof(path), 4096, 1024, 0);
  }
  FILE *f = fopen(path, "r+b");
  assert(f != NULL);
  struct ext2_fs fs;
  assert(ext2_mount_rw(&fs, file_read, file_write, f));
  assert(fs.ext2plus == ext2plus);

  struct ext2_info before;
  assert(ext2_info(&fs, &before));
  struct ext2_node node;
  assert(ext2_create(&fs, "/first.bin", false, 0644, NULL));
  assert(ext2_create(&fs, "/counter.bin", false, 0644, &node));
  struct ext2_info after_create;
  assert(ext2_info(&fs, &after_create));
  assert(after_create.free_inodes + 2 == before.free_inodes);

  assert(ext2_write_file(&fs, &node, 0, "x", 1) == 1);
  struct ext2_info after_write;
  assert(ext2_info(&fs, &after_write));
  assert(after_write.free_blocks + 1 == after_create.free_blocks);
  assert(ext2_flush(&fs));

  assert(ext2_mount_rw(&fs, file_read, file_write, f));
  struct ext2_info remounted;
  assert(ext2_info(&fs, &remounted));
  assert(remounted.free_blocks == after_write.free_blocks);
  assert(remounted.free_inodes == after_write.free_inodes);
  assert(ext2_drop_cache(&fs));
  assert(fclose(f) == 0);
  assert(remove(path) == 0);
}

static void test_malformed_directory_is_not_empty(void) {
  char path[256];
  make_ext2_image(path, sizeof(path), 4096, 1024, 0);
  FILE *f = fopen(path, "r+b");
  assert(f != NULL);
  struct ext2_fs fs;
  struct ext2_node dir;
  assert(ext2_mount_rw(&fs, file_read, file_write, f));
  assert(ext2_create(&fs, "/keep", true, 0755, &dir));
  assert(ext2_create(&fs, "/keep/child", false, 0644, NULL));
  assert(ext2_drop_cache(&fs));

  uint64_t first_rec_len = (uint64_t)dir.blocks[0] * fs.block_size + 4;
  uint8_t original[2];
  const uint8_t invalid[2] = {7, 0};
  assert(file_read(f, first_rec_len, original, sizeof(original)));
  assert(file_write(f, first_rec_len, invalid, sizeof(invalid)));
  uint64_t cursor = 0;
  struct vfs_dirent ent;
  assert(ext2_next_dirent(&fs, &dir, &cursor, &ent) == -EIO);
  assert(ext2_remove(&fs, "/keep") == -EIO);
  assert(ext2_drop_cache(&fs));
  assert(file_write(f, first_rec_len, original, sizeof(original)));
  struct ext2_node child;
  assert(ext2_lookup(&fs, "/keep/child", &child));
  assert(ext2_remove(&fs, "/keep") == -LINUX_ENOTEMPTY);
  assert(ext2_drop_cache(&fs));
  assert(fclose(f) == 0);
  assert(remove(path) == 0);
}

static void test_cache_flush_retry(void) {
  char path[256];
  make_ext2_image(path, sizeof(path), 4096, 1024, 0);
  FILE *f = fopen(path, "r+b");
  assert(f != NULL);
  struct retry_io io = {.file = f};
  struct ext2_fs fs;
  assert(ext2_mount_rw(&fs, retry_read, retry_write, &io));
  struct ext2_node node;
  assert(ext2_create(&fs, "/retry.bin", false, 0644, &node));
  assert(ext2_write_file(&fs, &node, 0, "x", 1) == 1);

  io.failed_writes = 1;
  assert(!ext2_mount_rw(&fs, retry_read, retry_write, &io));
  struct ext2_node fresh;
  char value = '\0';
  uint32_t read = 0;
  assert(ext2_lookup(&fs, "/retry.bin", &fresh));
  assert(ext2_read_file(&fs, &fresh, 0, &value, 1, &read));
  assert(read == 1 && value == 'x');

  struct ext2_node dir;
  assert(ext2_create(&fs, "/keep", true, 0755, &dir));
  assert(ext2_create(&fs, "/keep/.entry", false, 0644, NULL));
  assert(ext2_drop_cache(&fs));
  io.unreadable_offset = (uint64_t)dir.blocks[0] * fs.block_size;
  assert(ext2_remove(&fs, "/keep") == -EIO);
  assert(ext2_mknod(&fs, "/keep/new", 0100600, NULL) == -EIO);
  assert(!ext2_link(&fs, "/retry.bin", "/keep/link"));
  assert(!ext2_symlink(&fs, "/retry.bin", "/keep/link"));
  assert(ext2_remove(&fs, "/keep/.entry") == -EIO);
  io.unreadable_offset = 0;
  assert(ext2_lookup(&fs, "/keep/.entry", &fresh));
  assert(ext2_remove(&fs, "/keep") == -LINUX_ENOTEMPTY);

  assert(ext2_flush(&fs));
  assert(ext2_drop_cache(&fs));
  assert(ext2_mount_rw(&fs, retry_read, retry_write, &io));
  assert(ext2_lookup(&fs, "/retry.bin", &fresh));
  value = '\0';
  read = 0;
  assert(ext2_read_file(&fs, &fresh, 0, &value, 1, &read));
  assert(read == 1 && value == 'x');
  assert(ext2_drop_cache(&fs));
  assert(fclose(f) == 0);
  assert(remove(path) == 0);
}

static void test_large_file_write(struct ext2_fs *fs) {
  struct ext2_node node;
  assert(ext2_create(fs, "/large-write.bin", false, 0755, &node));

  uint32_t entries_per_block = fs->block_size / sizeof(uint32_t);
  uint64_t double_indirect_offset = (12ull + entries_per_block) * fs->block_size;
  const char payload[] = "crossed into double indirect allocation\n";

  int64_t wrote = ext2_write_file(fs, &node, double_indirect_offset, payload, sizeof(payload) - 1);
  assert(wrote == (int64_t)(sizeof(payload) - 1));

  struct ext2_node fresh;
  assert(ext2_lookup(fs, "/large-write.bin", &fresh));
  assert(fresh.size == double_indirect_offset + sizeof(payload) - 1);

  char got[sizeof(payload)] = {0};
  uint32_t read = 0;
  assert(ext2_read_file(fs, &fresh, double_indirect_offset, got, sizeof(payload) - 1, &read));
  assert(read == sizeof(payload) - 1);
  assert(strcmp(got, payload) == 0);

  assert(ext2_unlink(fs, "/large-write.bin"));
}

static void test_relative_symlink_with_dotdot(struct ext2_fs *fs) {
  struct ext2_node node;
  assert(ext2_create(fs, "/symlink-bin", true, 0755, NULL));
  assert(ext2_create(fs, "/symlink-lib", true, 0755, NULL));
  assert(ext2_create(fs, "/symlink-lib/llvm", true, 0755, NULL));
  assert(ext2_create(fs, "/symlink-lib/llvm/tool-real", false, 0755, &node));
  const char payload[] = "real tool\n";
  assert(ext2_write_file(fs, &node, 0, payload, sizeof(payload) - 1) == (int64_t)(sizeof(payload) - 1));
  assert(ext2_symlink(fs, "../symlink-lib/llvm/tool", "/symlink-bin/tool"));
  assert(ext2_symlink(fs, "tool-real", "/symlink-lib/llvm/tool"));

  struct ext2_node resolved;
  assert(ext2_lookup(fs, "/symlink-bin/tool", &resolved));
  assert(ext2_is_regular(&resolved));
  assert(resolved.size == sizeof(payload) - 1);
  assert(ext2_symlink(fs, "/symlink-lib/llvm", "/symlink-bin/alias"));
  assert(ext2_symlink(fs, "alias/../llvm/tool-real", "/symlink-bin/through-parent"));
  struct ext2_node through_parent;
  assert(ext2_lookup(fs, "/symlink-bin/through-parent", &through_parent) && through_parent.ino == resolved.ino);
  assert(!ext2_lookup(fs, "/symlink-bin/tool/", &through_parent));
  for (int i = 0; i < 20; ++i) {
    char target[32], path[48];
    if (i) {
      snprintf(target, sizeof(target), "step%d", i - 1);
    } else {
      strcpy(target, "tool");
    }
    snprintf(path, sizeof(path), "/symlink-bin/step%d", i);
    assert(ext2_symlink(fs, target, path));
  }
  assert(ext2_lookup(fs, "/symlink-bin/step19", &through_parent) && through_parent.ino == resolved.ino);
  assert(ext2_symlink(fs, "cycle", "/symlink-bin/cycle"));
  assert(!ext2_lookup(fs, "/symlink-bin/cycle", &through_parent));
}

static void test_full_length_names(struct ext2_fs *fs) {
  char path[1 + EXT2_NAME_MAX + 1] = "/";
  memset(path + 1, 'a', EXT2_NAME_MAX);
  struct ext2_node a, b, found;
  assert(ext2_create(fs, path, false, 0644, &a));
  path[EXT2_NAME_MAX] = 'b';
  assert(ext2_create(fs, path, false, 0644, &b) && b.ino != a.ino);
  assert(ext2_lookup(fs, path, &found) && found.ino == b.ino);
  assert(ext2_drop_cache(fs));
  path[EXT2_NAME_MAX] = 'a';
  assert(ext2_lookup(fs, path, &found) && found.ino == a.ino);
  path[EXT2_NAME_MAX] = 'b';
  assert(ext2_lookup(fs, path, &found) && found.ino == b.ino);

  uint32_t inos[1200];
  for (size_t i = 0; i < sizeof(inos) / sizeof(inos[0]); ++i) {
    snprintf(path + EXT2_NAME_MAX - 3, 5, "%04zu", i);
    assert(ext2_create(fs, path, false, 0644, &found));
    inos[i] = found.ino;
  }
  for (size_t i = 0; i < sizeof(inos) / sizeof(inos[0]); ++i) {
    snprintf(path + EXT2_NAME_MAX - 3, 5, "%04zu", i);
    assert(ext2_lookup(fs, path, &found) && found.ino == inos[i]);
  }
}

static void test_mutations(const char *image_path) {
  char tmp_path[256];
  snprintf(tmp_path, sizeof(tmp_path), "/tmp/spore-ext2-test-%ld.img", (long)getpid());
  copy_file(image_path, tmp_path);

  FILE *f = fopen(tmp_path, "r+b");
  assert(f != NULL);
  struct ext2_fs fs;
  assert(ext2_mount_rw(&fs, file_read, file_write, f));
  struct ext2_info before, after;
  struct ext2_node anonymous;
  assert(ext2_info(&fs, &before));
  assert(ext2_tmpfile(&fs, 0600, 0, 0, true, &anonymous));
  assert(ext2_write_file(&fs, &anonymous, 0, "x", 1) == 1);
  ext2_release_inode(&fs, anonymous.ino);
  assert(ext2_info(&fs, &after));
  assert(before.inode_count - before.free_inodes == after.inode_count - after.free_inodes);
  assert(before.free_blocks == after.free_blocks);

  struct ext2_node named;
  assert(ext2_create(&fs, "/open", false, 0600, &named));
  assert(ext2_retain_inode(&fs, named.ino));
  assert(ext2_retain_inode(&fs, named.ino));
  assert(ext2_write_file(&fs, &named, 0, "open", 4) == 4);
  assert(ext2_info(&fs, &before));
  assert(ext2_unlink(&fs, "/open"));
  assert(!ext2_link_inode(&fs, named.ino, "/revived"));
  assert(ext2_drop_cache(&fs));
  assert(!ext2_mount_rw(&fs, file_read, file_write, f));
  ext2_release_inode(&fs, named.ino);
  assert(ext2_inode(&fs, named.ino, &named) && named.links_count == 0 && named.size == 4);
  ext2_release_inode(&fs, named.ino);
  assert(ext2_info(&fs, &after));
  assert(after.free_blocks == before.free_blocks + 1);
  assert(after.inode_count - after.free_inodes + 1 == before.inode_count - before.free_inodes);

  test_large_file_write(&fs);
  test_relative_symlink_with_dotdot(&fs);
  test_full_length_names(&fs);

  assert(ext2_create(&fs, "/empty-dir", true, 0755, NULL));
  assert(ext2_unlink(&fs, "/empty-dir"));
  assert(ext2_create(&fs, "/dot-hidden-dir", true, 0755, NULL));
  assert(ext2_create(&fs, "/dot-hidden-dir/.keep", false, 0644, NULL));
  assert(!ext2_unlink(&fs, "/dot-hidden-dir"));
  assert(ext2_unlink(&fs, "/dot-hidden-dir/.keep"));
  assert(ext2_unlink(&fs, "/dot-hidden-dir"));

  assert(ext2_create(&fs, "/apkdir", true, 0755, NULL));
  for (int i = 0; i < 128; ++i) {
    char tmp[128];
    char final[128];
    snprintf(tmp, sizeof(tmp), "/apkdir/.apk.%048d", i);
    snprintf(final, sizeof(final), "/apkdir/git-tool-%03d", i);
    assert(ext2_symlink(&fs, "../../bin/git", tmp));
    assert(ext2_rename(&fs, tmp, final));
    struct ext2_node node;
    assert(!ext2_lstat(&fs, tmp, &node));
    assert(ext2_lstat(&fs, final, &node));
    assert(ext2_is_symlink(&node));
    assert_readlink(&fs, final, "../../bin/git");
  }

  assert(ext2_symlink(&fs, "old", "/apkdir/.apk.replace"));
  assert(ext2_rename(&fs, "/apkdir/.apk.replace", "/apkdir/replace"));
  assert_readlink(&fs, "/apkdir/replace", "old");
  for (int i = 0; i < 32; ++i) {
    char target[32];
    snprintf(target, sizeof(target), "new-%02d", i);
    assert(ext2_symlink(&fs, target, "/apkdir/.apk.replace"));
    assert(ext2_rename(&fs, "/apkdir/.apk.replace", "/apkdir/replace"));
    assert_readlink(&fs, "/apkdir/replace", target);
    struct ext2_node node;
    assert(!ext2_lstat(&fs, "/apkdir/.apk.replace", &node));
  }

  assert(ext2_drop_cache(&fs));
  assert(fclose(f) == 0);

  FILE *original = fopen(image_path, "rb");
  assert(original != NULL);
  struct ext2_fs original_fs;
  struct ext2_node original_node;
  assert(ext2_mount(&original_fs, file_read, original));
  assert(!ext2_lookup(&original_fs, "/apkdir", &original_node));
  assert(ext2_drop_cache(&original_fs));
  assert(fclose(original) == 0);

  assert(remove(tmp_path) == 0);
}

int main(int argc, char **argv) {
  assert(argc == 1 || argc == 2);
  test_block_group_boundary(1024, 20000, 0, 8500);
  test_block_group_boundary(4096, 8192, 2048, 3000);
  test_full_disk_short_write();
  test_ext2plus_dynamic_inodes();
  test_superblock_counter_coherence(false);
  test_superblock_counter_coherence(true);
  test_cache_flush_retry();
  test_malformed_directory_is_not_empty();

  if (argc == 1) {
    char image[256];
    make_ext2_image(image, sizeof(image), 4096, 16384, 0);
    test_mutations(image);
    assert(remove(image) == 0);
    return 0;
  }

  FILE *f = fopen(argv[1], "rb");
  assert(f != NULL);

  struct ext2_fs fs;
  assert(ext2_mount(&fs, file_read, f));
  assert(fs.block_size == 1024 || fs.block_size == 4096);

  struct ext2_node root;
  assert(ext2_lookup(&fs, "/", &root));
  assert(ext2_is_dir(&root));

  struct ext2_node motd;
  assert(ext2_lookup(&fs, "/etc/motd", &motd));
  assert(ext2_is_regular(&motd));
  char buf[64] = {0};
  uint32_t got = 0;
  assert(ext2_read_file(&fs, &motd, 0, buf, sizeof(buf) - 1, &got));
  assert(got > 0);
  assert(strstr(buf, "Spore") != NULL || strstr(buf, "spore") != NULL);

  struct ext2_node bin;
  assert(ext2_lookup(&fs, "/bin", &bin));
  assert(ext2_is_dir(&bin));
  bool saw_sh = false;
  bool saw_df = false;
  struct vfs_dirent ent;
  uint64_t cursor = 0;
  while (ext2_next_dirent(&fs, &bin, &cursor, &ent) == 1) {
    if (strcmp(ent.name, "sh") == 0) { saw_sh = true; }
    if (strcmp(ent.name, "df") == 0) { saw_df = true; }
  }
  assert(saw_sh && saw_df);

  struct ext2_node df;
  assert(ext2_lookup(&fs, "/bin/df", &df));
  assert(ext2_is_regular(&df));
  assert(ext2_read_file(&fs, &df, 0, buf, 4, &got));
  assert(got == 4 && memcmp(buf,
                            "\x7f"
                            "ELF",
                            4) == 0);

  struct ext2_node loader;
  assert(ext2_lookup(&fs, "/lib/ld-musl-aarch64.so.1", &loader));
  assert(ext2_is_regular(&loader));
  assert(loader.size > 512 * 1024);

  struct ext2_node libc;
  assert(ext2_lookup(&fs, "/lib/libc.so", &libc));
  assert(ext2_is_regular(&libc));

  assert(ext2_drop_cache(&fs));
  fclose(f);
  test_mutations(argv[1]);
  return 0;
}
