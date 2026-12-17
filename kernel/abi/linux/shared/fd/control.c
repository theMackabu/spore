#include "abi/linux/shared/open.h"
#include "handlers.h"
#include "proc/fd.h"
#include "proc/pipe.h"

enum {
  F_DUPFD = 0,
  F_GETFD = 1,
  F_SETFD = 2,
  F_DUPFD_CLOEXEC = 1030,
  F_SETPIPE_SZ = 1031,
  F_GETPIPE_SZ = 1032,
  F_ADD_SEALS = 1033,
  F_GET_SEALS = 1034,
  F_GETLK = 5,
  F_SETLK = 6,
  F_SETLKW = 7,
  F_OFD_GETLK = 36,
  F_OFD_SETLK = 37,
  F_OFD_SETLKW = 38,
  F_GETFL = 3,
  F_SETFL = 4,
  EINVAL = 22,
  EOPNOTSUPP = 95,
};

int64_t sys_fcntl(struct trap_frame *frame, uint64_t fd_num, uint64_t cmd, uint64_t arg) {
  if (cmd == F_DUPFD) { return cell_fd_dup((int)fd_num, (int)arg); }
  if (cmd == F_DUPFD_CLOEXEC) {
    int fd = cell_fd_dup((int)fd_num, (int)arg);
    if (fd >= 0) {
      int rc = cell_fd_set_fd_flags(fd, 1);
      if (rc < 0) { return rc; }
    }
    return fd;
  }
  if ((cmd >= F_GETLK && cmd <= F_SETLKW) || (cmd >= F_OFD_GETLK && cmd <= F_OFD_SETLKW)) {
    return sys_record_lock(frame, fd_num, arg, cmd == F_GETLK || cmd == F_OFD_GETLK,
                           cmd == F_SETLKW || cmd == F_OFD_SETLKW, cmd >= F_OFD_GETLK);
  }
  if (cmd == F_GETFD) { return cell_fd_get_fd_flags((int)fd_num); }
  if (cmd == F_SETFD) { return cell_fd_set_fd_flags((int)fd_num, (int)arg); }
  if (cmd == F_GETFL) { return cell_fd_get_flags((int)fd_num); }
  if (cmd == F_SETFL) { return cell_fd_set_flags((int)fd_num, (int)arg); }
  if (cmd == F_SETPIPE_SZ || cmd == F_GETPIPE_SZ) {
    return cell_pipe_capacity(cell_fd_file(fd_num), cmd == F_SETPIPE_SZ, (unsigned)arg);
  }
  if (cmd == F_ADD_SEALS) { return cell_fd_add_seals((int)fd_num, (uint32_t)arg); }
  if (cmd == F_GET_SEALS) { return cell_fd_get_seals((int)fd_num); }
  return -(int64_t)EINVAL;
}

int64_t sys_close_range(uint64_t first, uint64_t end, uint64_t flags) {
  const uint64_t close_range_unshare = 1u << 1;
  const uint64_t close_range_cloexec = 1u << 2;
  if ((unsigned)first > (unsigned)end) { return -(int64_t)EINVAL; }
  if ((flags & ~(close_range_unshare | close_range_cloexec)) != 0) { return -(int64_t)EINVAL; }
  if ((flags & close_range_unshare) != 0) { return -(int64_t)EOPNOTSUPP; }
  cell_close_fd_range((unsigned)first, (unsigned)end, (flags & close_range_cloexec) != 0);
  return 0;
}

int sys_fadvise(int fd, uint64_t off, int64_t len, int advice) {
  struct open_file *file = cell_fd_file(fd);
  if (!file || (file->flags & LINUX_O_PATH)) { return -9; }
  if (file->type == OPEN_PIPE) { return -29; }
  if (file->type != OPEN_VFS || off > INT64_MAX || len < 0 || advice < 0 || advice > 5) { return -EINVAL; }
  if (advice == 3 || advice == 4) {
    if (!vfs_refresh(&file->node, &file->node)) { return -5; }
    vfs_advise_pages(&file->node, off, len ? off + len : UINT64_MAX, advice == 4);
  } else {
    file->read_advice = advice;
  }
  return 0;
}
