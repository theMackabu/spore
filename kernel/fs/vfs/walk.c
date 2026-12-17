#include "fs/procfs.h"
#include "internal.h"
#include "lib/kstr.h"
#include "lib/mem.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/limits.h"

bool vfs_path_needs_walk(const char *s, size_t len) {
  // Standard descriptor and compatibility links cross filesystem boundaries.
  // Check components here so relative lookups use the same walk as absolute ones.
  for (size_t i = 0; i + 3 <= len; ++i) {
    if (i && s[i - 1] != '/') { continue; }
    if ((i + 3 == len || s[i + 3] == '/') &&
        (!kmemcmp(s + i, "sys", 3) || !kmemcmp(s + i, "dev", 3) || !kmemcmp(s + i, "run", 3))) {
      return true;
    }
    if (i + 4 <= len && (i + 4 == len || s[i + 4] == '/') &&
        (!kmemcmp(s + i, "proc", 4) || !kmemcmp(s + i, "mtab", 4))) {
      return true;
    }
  }
  return false;
}

static void up(char *out, size_t *length, size_t floor) {
  while (*length > floor && out[*length - 1] != '/') {
    --*length;
  }
  if (*length > floor) { --*length; }
  out[*length] = 0;
}

static bool same_mount(const struct vfs_node *a, const struct vfs_node *b) {
  return a->mount_id == b->mount_id && a->dev_id == b->dev_id;
}

static int walk(const char *root, const char *base, size_t base_len, const char *path, size_t length, bool follow_final,
                char *out, size_t cap, const char *start, unsigned resolve) {
  char todo[2][2 * CELL_PATH_MAX + 2];
  size_t prefix = length && *path == '/' ? 0 : base_len;
  if (prefix + length + 2 > sizeof(todo[0])) { return -36; }
  kmemcpy(todo[0], base, prefix);
  if (prefix) { todo[0][prefix++] = '/'; }
  kmemcpy(todo[0] + prefix, path, length);
  todo[0][prefix + length] = 0;
  size_t floor = kstrlen(root), used = kstrlen(start);
  if (!floor || used < floor || used >= cap) { return -36; }
  kmemcpy(out, start, used + 1);
  struct vfs_node origin;
  if ((resolve & RESOLVE_NO_XDEV) && !vfs_lookup_component(start, true, &origin)) { return -2; }
  unsigned links = 0;
  const char *p = todo[0];
  for (;;) {
    while (*p == '/') {
      ++p;
    }
    if (!*p) { return 0; }
    const char *name = p;
    while (*p && *p != '/') {
      ++p;
    }
    size_t n = p - name;
    if (n == 1 && *name == '.') { continue; }
    if (n == 2 && name[0] == '.' && name[1] == '.') {
      if (used == floor && (resolve & RESOLVE_BENEATH)) { return -18; }
      up(out, &used, floor);
      if (resolve & RESOLVE_NO_XDEV) {
        struct vfs_node parent_node;
        if (!vfs_lookup_component(out, true, &parent_node) || !same_mount(&origin, &parent_node)) { return -18; }
      }
      continue;
    }
    size_t parent = used;
    if (used + (used > 1) + n >= cap) { return -36; }
    if (used > 1) { out[used++] = '/'; }
    kmemcpy(out + used, name, n);
    used += n;
    out[used] = 0;
    if (!*p && !follow_final && !resolve) { return 0; }
    struct vfs_node node;
    if (resolve & RESOLVE_CACHED) {
      if (!vfs_lookup_cache_get(out, true, &node)) { return -11; }
    } else if (!vfs_lookup_component(out, true, &node)) {
      return resolve && !*p ? 0 : -2;
    }
    if ((resolve & RESOLVE_NO_XDEV) && !same_mount(&origin, &node)) { return -18; }
    if (!*p && !follow_final) { return 0; }
    bool link = (node.mode & 0170000) == 0120000;
    if (link && (resolve & RESOLVE_NO_SYMLINKS)) { return -40; }
    if (link && node.backend == VFS_PROC && node.device != RAMFS_DEV_PROC_SELF &&
        (resolve & (RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV | RESOLVE_BENEATH | RESOLVE_IN_ROOT))) {
      return -40;
    }
    if ((node.backend == VFS_EXT2 || node.backend == VFS_RAMFS) && (node.mode & 0170000) == 0120000) {
      if (++links > 40) { return -40; }
      char *next = todo[links % 2];
      size_t len;
      if (!node.size || node.size >= CELL_PATH_MAX || !vfs_readlink(&node, next, CELL_PATH_MAX, &len)) { return -36; }
      size_t suffix = kstrlen(p);
      if (len + suffix >= sizeof(todo[0])) { return -36; }
      kmemcpy(next + len, p, suffix + 1);
      if (*next == '/') {
        if (resolve & RESOLVE_BENEATH) { return -18; }
        if ((resolve & RESOLVE_NO_XDEV) && !str_eq(root, start)) {
          struct vfs_node base_node;
          if (!vfs_lookup_component(root, true, &base_node) || !same_mount(&origin, &base_node)) { return -18; }
        }
      }
      used = *next == '/' ? floor : parent;
      out[used] = 0;
      p = next;
    } else if (node.backend == VFS_PROC && node.device == RAMFS_DEV_PROC_PID_ROOT) {
      const struct domain *d = cell_find_domain(node.proc.pid);
      if (!vfs_proc_may_inspect(d) || !str_eq(root, d->chroot)) { return -13; }
      used = floor;
      out[used] = 0;
    } else if (*p && node.backend == VFS_PROC && node.device == RAMFS_DEV_PROC_PID_FD && node.proc.fd >= 0) {
      struct vfs_node target;
      if (node.proc.pid != cell_current_pid()) { return -13; }
      if (!cell_fd_stat(node.proc.fd, &target)) { return -2; }
      if (!target.is_dir) { return -20; }
      int rc = vfs_directory_path(&target, root, out, cap);
      if (rc) { return rc; }
      used = kstrlen(out);
    } else if (*p && !node.is_dir) {
      if (node.backend != VFS_PROC || !vfs_lookup_component(out, false, &node) || !node.is_dir) { return -20; }
    }
  }
}

int vfs_walk(const char *root, const char *base, size_t base_len, const char *path, size_t length, bool follow_final,
             char *out, size_t cap) {
  return walk(root, base, base_len, path, length, follow_final, out, cap, root, 0);
}

int vfs_walk_from(const char *start, const char *path, size_t length, bool follow, unsigned resolve, char *out,
                  size_t cap) {
  const char *root = resolve & (RESOLVE_BENEATH | RESOLVE_IN_ROOT) ? start : cell_current_chroot();
  return walk(root, "", 0, path, length, follow, out, cap, start, resolve);
}
