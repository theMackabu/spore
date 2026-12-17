#pragma once
#include <stdbool.h>
struct landlock;
struct vfs_node;
enum {
  LL_EXEC = 1,
  LL_WRITE = 2,
  LL_READ = 4,
  LL_LIST = 8,
  LL_RMDIR = 16,
  LL_UNLINK = 32,
  LL_CHAR = 64,
  LL_DIR = 128,
  LL_REG = 256,
  LL_SOCK = 512,
  LL_FIFO = 1024,
  LL_BLOCK = 2048,
  LL_SYM = 4096,
  LL_ALL = 8191
};
struct landlock *landlock_retain(struct landlock *layer);
void landlock_release(struct landlock *layer);
bool landlock_allowed(const char *path, const struct vfs_node *target, unsigned rights);
bool landlock_entry(const char *path, unsigned rights);
int landlock_move(const char *old, const char *new_path, bool link);
