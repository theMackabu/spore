#include "abi/linux/shared/open.h"
#include "abi/linux/shared/fs/file_abi.h"
#include "abi/linux/shared/usercopy.h"
#include "fs/notify.h"
#include "fs/procfs.h"
#include "fs/vfs.h"
#include "handlers.h"
#include "lib/kstr.h"
#include "lib/mem.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/landlock.h"
#include "proc/memory.h"
#include "proc/policy.h"

enum {
  O_CREAT = 0100,
  O_EXCL = 0200,
  O_TRUNC = 01000,
#ifdef SPORE_NATIVE_PORT
  O_DIRECTORY = 00200000,
  O_NOFOLLOW = 00400000,
#else
  O_DIRECTORY = 040000,
  O_NOFOLLOW = 0100000,
#endif
};

static size_t append_literal(char *dst, size_t cap, size_t len, const char *text) {
  while (*text != '\0' && len + 1 < cap) {
    dst[len++] = *text++;
  }
  if (cap != 0) { dst[len] = '\0'; }
  return len;
}

static size_t append_u64(char *dst, size_t cap, size_t len, uint64_t value) {
  char tmp[20];
  size_t n = 0;
  do {
    tmp[n++] = (char)('0' + (value % 10));
    value /= 10;
  } while (value != 0 && n < sizeof(tmp));
  while (n > 0 && len + 1 < cap) {
    dst[len++] = tmp[--n];
  }
  if (cap != 0) { dst[len] = '\0'; }
  return len;
}

static int scoped_path(int dirfd, uint64_t addr, unsigned flags, unsigned resolve, struct syscall_path *name) {
  char raw[CELL_PATH_MAX], start[CELL_PATH_MAX];
  int64_t n = syscall_read_user_string(addr, raw, sizeof(raw));
  if (n < 0) { return n == -E2BIG ? -ENAMETOOLONG : (int)n; }
  if (n == 1) { return -ENOENT; }
  if (raw[0] == '/' && (resolve & RESOLVE_BENEATH)) { return -EXDEV; }
  const char *root = cell_current_chroot();
  if (raw[0] == '/' && !(resolve & RESOLVE_IN_ROOT)) {
    copy_cstr(start, sizeof(start), root);
  } else {
    int rc = syscall_resolve_path_at(dirfd, ".", start, sizeof(start));
    if (rc) { return rc; }
    if (dirfd != AT_FDCWD) {
      struct vfs_node current, opened;
      if (!vfs_lookup(start, &current) || !cell_fd_stat(dirfd, &opened) || current.ino != opened.ino ||
          current.dev_id != opened.dev_id || current.mount_id != opened.mount_id) {
        return -116;
      }
    }
  }
  name->trailing_slash = raw[n - 2] == '/';
  bool follow = name->trailing_slash || (!(flags & O_NOFOLLOW) && (flags & (O_CREAT | O_EXCL)) != (O_CREAT | O_EXCL));
  int rc = vfs_walk_from(start, raw, n - 1, follow, resolve, name->resolved, sizeof(name->resolved));
  if (rc) { return rc; }
  const char *visible = name->resolved + (root[1] ? kstrlen(root) : 0);
  copy_cstr(name->visible, sizeof(name->visible), *visible ? visible : "/");
  return 0;
}

static int64_t open_at(struct trap_frame *frame, uint64_t dirfd, uint64_t path_addr, uint64_t flags, uint64_t mode,
                       unsigned resolve) {
  struct syscall_path name;
  int64_t rc =
    resolve ? scoped_path((int)dirfd, path_addr, flags, resolve, &name) : syscall_read_path_at(dirfd, path_addr, &name);
  if (rc) { return rc; }
  char *path = name.resolved;
  const char *display = name.visible;
  bool path_only = flags & LINUX_O_PATH;
  if (path_only) { flags &= LINUX_O_PATH | O_DIRECTORY | O_NOFOLLOW | LINUX_O_CLOEXEC; }
  uint64_t access = linux_open_readable(flags) ? R_OK : 0;
  if (linux_open_writable(flags) || (flags & O_TRUNC)) { access |= W_OK; }
  uint8_t rights = syscall_fs_rights_from_access(access);
  if (flags & (O_CREAT | O_TMPFILE_BIT)) { rights |= CELL_FS_WRITE; }
  if (!cell_fs_path_allowed(path, rights)) { return -EPERM; }
  unsigned ll = (access & R_OK ? LL_READ : 0) | (access & W_OK ? LL_WRITE : 0);
  if ((flags & O_TMPFILE_BIT) != 0) {
    if ((flags & (O_CREAT | O_DIRECTORY)) != O_DIRECTORY ||
        ((flags & LINUX_O_ACCMODE) != LINUX_O_RDWR && (flags & LINUX_O_ACCMODE) != LINUX_O_WRONLY)) {
      return -EINVAL;
    }
    struct vfs_node dir, tmp;
    if (!vfs_lookup(path, &dir)) { return -ENOENT; }
    if (!dir.is_dir) { return -ENOTDIR; }
    if (!landlock_allowed(path, &dir, ll | LL_REG)) return -EACCES;
    if (!syscall_node_access_allowed(&dir, W_OK | X_OK)) { return -EACCES; }
    int rc = vfs_tmpfile(&dir, cell_creation_mode(mode), cell_current_fsuid(), cell_current_fsgid(),
                         (flags & O_EXCL) == 0, &tmp);
    if (rc < 0) { return rc; }
    size_t len = kstrlen(name.visible);
    len = append_literal(name.visible, sizeof(name.visible), len, len == 1 ? "#" : "/#");
    len = append_u64(name.visible, sizeof(name.visible), len, tmp.ino);
    append_literal(name.visible, sizeof(name.visible), len, " (deleted)");
    int fd = cell_fd_open_node(&tmp, flags, name.visible, NULL, NULL);
    vfs_release_node(&tmp);
    return fd;
  }
  bool exclusive = (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL);
  bool nofollow = (flags & O_NOFOLLOW) && !name.trailing_slash;
  bool directory = (flags & O_DIRECTORY) || name.trailing_slash;
  if ((flags & (O_DIRECTORY | O_CREAT)) == (O_DIRECTORY | O_CREAT)) { return -EINVAL; }
  int proc_fd;
  struct vfs_node node;
  bool exists;
  exists = (nofollow || exclusive) ? vfs_lstat(path, &node) : vfs_lookup(path, &node);
  if (!nofollow && !exclusive && exists && node.backend == VFS_PROC && node.device == RAMFS_DEV_PROC_PID_EXE) {
    const struct domain *d = cell_find_domain(node.proc.pid);
    const struct domain *caller = cell_current_domain_internal();
    if (!vfs_proc_may_inspect(d) || caller->mount_ns != d->mount_ns || !str_eq(caller->chroot, d->chroot) ||
        (access & W_OK) || (flags & O_TRUNC) || !cell_fs_path_allowed(d->exec_path, rights)) {
      return -EACCES;
    }
    // Main ELF VMAs retain their file after the executable is unlinked.
    const struct vma_list *list = cell_domain_vmas_const(d);
    const struct vma *image = NULL;
    for (size_t i = 0; list && i < list->count; ++i) {
      const struct vma *v = vma_at(list, i);
      if (v->type == VMA_FILE && !v->path[0] && (v->prot & VMM_USER_EXEC)) {
        image = v;
        break;
      }
    }
    if (!image || !vfs_refresh(&image->file_node, &node)) { return -ENOENT; }
    display = d->exec_path;
  }
  if (!nofollow && exists && node.backend == VFS_PROC && node.device == RAMFS_DEV_PROC_PID_FD && node.proc.fd >= 0) {
    if (node.proc.pid != cell_current_pid()) { return -EACCES; }
    proc_fd = node.proc.fd;
    struct open_file *target = cell_file_at(cell_current_domain_internal(), proc_fd);
    if (!target) { return -ENOENT; }
    if (exclusive) { return -EEXIST; }
    if (directory && !cell_fd_is_dir(proc_fd)) { return -ENOTDIR; }
    if (target->type != OPEN_VFS) {
      if (cell_current_domain_internal()->landlock && !landlock_allowed(path, &node, ll)) return -EACCES;
      if (path_only) { return -6; }
      int fd = cell_fd_dup(proc_fd, 0);
      if (fd >= 0 && (flags & LINUX_O_CLOEXEC)) { cell_fd_set_fd_flags(fd, 1); }
      return fd;
    }
    if (!cell_fd_stat(proc_fd, &node)) { return -ENOENT; }
    display = target->path;
  }
  if (!exists) {
    if (!(flags & O_CREAT)) { return -ENOENT; }
    if (directory) { return -EISDIR; }
    if (!landlock_entry(path, ll | LL_REG)) return -EACCES;
    rc = syscall_may_change_entry(path, false);
    if (rc) { return rc; }
    if (!vfs_create(path, cell_creation_mode(mode), &node)) { return -ENOENT; }
    (void)vfs_chown_node(&node, cell_current_fsuid(), cell_current_fsgid());
    if (!vfs_refresh(&node, &node)) { return -EIO; }
  } else {
    if (!landlock_allowed(display == name.visible ? path : display, &node, node.is_dir && !path_only ? LL_LIST : ll))
      return -EACCES;
    if ((access & W_OK) && (node.is_dir || (node.mode & S_IFMT) == S_IFREG) && vfs_readonly_node(&node)) { return -30; }
    if (exclusive) { return -EEXIST; }
    if (nofollow && !path_only && (node.mode & S_IFMT) == S_IFLNK) { return -ELOOP; }
    if (directory && !node.is_dir) { return -ENOTDIR; }
    if (node.is_dir && ((flags & (O_CREAT | O_TRUNC)) || linux_open_writable(flags))) { return -EISDIR; }
    if (!syscall_node_access_allowed(&node, access)) { return -EACCES; }
    if ((flags & O_TRUNC) && (node.mode & S_IFMT) == S_IFREG && node.device == RAMFS_DEV_NONE) {
      if (vfs_truncate_sealed(&node, 0)) { return -EPERM; }
      if (!vfs_truncate(&node, 0) || !vfs_refresh(&node, &node)) { return -EIO; }
      fsnotify_node_event(&node, path, FS_MODIFY);
    }
  }
  return cell_fd_open_node(&node, (uint32_t)flags, display, path, frame);
}

int64_t sys_openat(struct trap_frame *frame, uint64_t dirfd, uint64_t path, uint64_t flags, uint64_t mode) {
  return open_at(frame, dirfd, path, flags, mode, 0);
}

int64_t sys_openat2(struct trap_frame *frame, uint64_t dirfd, uint64_t path, uint64_t addr, uint64_t size) {
  struct {
    uint64_t flags, mode, resolve;
  } how;
  if (size < sizeof(how)) { return -EINVAL; }
  if (size > 4096) { return -E2BIG; }
  if (!syscall_user_readable(addr, size) || !vmm_copy_from_user(syscall_active_as(), &how, addr, sizeof(how))) {
    return -EFAULT;
  }
  for (size_t i = sizeof(how); i < size; ++i) {
    uint8_t byte;
    if (!vmm_copy_from_user(syscall_active_as(), &byte, addr + i, 1)) { return -EFAULT; }
    if (byte) { return -E2BIG; }
  }
  constexpr unsigned valid = 07777777u | LINUX_O_PATH | O_TMPFILE_BIT;
  if (how.flags & ~(uint64_t)(valid & ~074u) || (how.mode & ~07777ull) || (how.resolve & ~63ull) ||
      (how.mode && !(how.flags & (O_CREAT | O_TMPFILE_BIT))) ||
      ((how.flags & LINUX_O_PATH) &&
       (how.flags & ~(uint64_t)(LINUX_O_PATH | O_DIRECTORY | O_NOFOLLOW | LINUX_O_CLOEXEC))) ||
      ((how.resolve & RESOLVE_BENEATH) && (how.resolve & RESOLVE_IN_ROOT))) {
    return -EINVAL;
  }
  if ((how.resolve & RESOLVE_CACHED) && (how.flags & (O_CREAT | O_TRUNC | O_TMPFILE_BIT))) { return -11; }
  return open_at(frame, dirfd, path, how.flags, how.mode, how.resolve);
}
