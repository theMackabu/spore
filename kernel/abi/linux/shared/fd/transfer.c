#include "abi/linux/shared/open.h"
#include "abi/linux/shared/usercopy.h"
#include "fs/notify.h"
#include "handlers.h"
#include "lib/mem.h"
#include "mm/pmm.h"
#include "net/socket.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/io.h"
#include "proc/pipe.h"
#include "proc/poll.h"
#include "proc/signal.h"
#include "proc/thread.h"

enum {
  EBADF = 9,
  EAGAIN = 11,
  EFAULT = 14,
  EINVAL = 22,
  ESPIPE = 29,
  EPIPE = 32,
  SPLICE_F_NONBLOCK = 2,
  O_NONBLOCK = 04000,
  O_APPEND = 02000
};

static int offset(struct open_file *f, uint64_t ptr, uint64_t *pos) {
  *pos = f->offset;
  if (!ptr) { return 0; }
  if (f->type != OPEN_VFS) { return -ESPIPE; }
  if (!syscall_user_readable(ptr, sizeof(*pos)) || !syscall_user_writable(ptr, sizeof(*pos)) ||
      !vmm_copy_from_user(syscall_active_as(), pos, ptr, sizeof(*pos))) {
    return -EFAULT;
  }
  return *pos > INT64_MAX ? -EINVAL : 0;
}

static bool advance(struct open_file *file, uint64_t ptr, uint64_t pos) {
  if (ptr) { return vmm_copy_to_user(syscall_active_as(), ptr, &pos, sizeof(pos)); }
  if (file->type == OPEN_VFS && file->node.device == RAMFS_DEV_NONE) { file->offset = pos; }
  return true;
}

static int fill(void *ctx, uint8_t *dst, size_t n) {
  uint8_t **cursor = ctx;
  kmemcpy(dst, *cursor, n);
  *cursor += n;
  return 0;
}

static int drain(void *ctx, const uint8_t *src, size_t n) {
  uint8_t **cursor = ctx;
  kmemcpy(*cursor, src, n);
  *cursor += n;
  return 0;
}

static struct pipe_obj *stream(struct open_file *file, bool write) {
  if (file->type == OPEN_PIPE) { return file->pipe; }
  if (file->type != OPEN_UNIX_STREAM || !file->unix_connected) { return NULL; }
  return write ? file->unix_tx_pipe : file->unix_rx_pipe;
}

static bool regular(struct open_file *file) {
  return file->type == OPEN_VFS && file->node.device == RAMFS_DEV_NONE && (file->node.mode & 0170000) == 0100000 &&
         (file->node.backend == VFS_EXT2 || file->node.backend == VFS_RAMFS);
}

int64_t sys_transfer(struct trap_frame *frame, enum transfer_kind kind, int in_fd, uint64_t in_ptr, int out_fd,
                     uint64_t out_ptr, uint64_t len, unsigned flags) {
  struct open_file *in = cell_fd_file(in_fd), *out = cell_fd_file(out_fd);
  if (!in || !out || ((in->flags | out->flags) & LINUX_O_PATH) || !linux_open_readable(in->flags) ||
      (out->type != OPEN_SOCKET && out->type != OPEN_UNIX_STREAM && !linux_open_writable(out->flags))) {
    return -EBADF;
  }
  if (flags & ~(unsigned)(kind == COPY_RANGE ? 0 : 15)) { return -EINVAL; }
  if (out->flags & O_APPEND) { return kind == COPY_RANGE ? -EBADF : -EINVAL; }
  if ((kind == TEE && (in->type != OPEN_PIPE || out->type != OPEN_PIPE)) ||
      (kind == SPLICE && in->type != OPEN_PIPE && out->type != OPEN_PIPE)) {
    return -EINVAL;
  }
  if ((kind == COPY_RANGE || kind == SEND_FILE) && !regular(in)) { return in->node.is_dir ? -21 : -EINVAL; }
  if (kind == COPY_RANGE && !regular(out)) { return out->node.is_dir ? -21 : -EINVAL; }
  if (kind == COPY_RANGE && in->node.dev_id != out->node.dev_id) { return -18; }
  struct pipe_obj *src = stream(in, false), *dst = stream(out, true);
  if ((src && src == dst) || cell_pipe_is_packet(src) || cell_pipe_is_packet(dst)) { return -EINVAL; }
  uint64_t from, to;
  int rc = offset(in, in_ptr, &from);
  if (!rc) { rc = offset(out, out_ptr, &to); }
  if (rc) { return rc; }
  if (!len) { return 0; }
  if (len > 0x7ffff000) { len = 0x7ffff000; }
  if (regular(in)) {
    if (!vfs_refresh(&in->node, &in->node)) { return -5; }
    if (from >= in->node.size) { return 0; }
    if (len > in->node.size - from) { len = in->node.size - from; }
  } else if (!src && in->type != OPEN_SOCKET && !(in->type == OPEN_VFS && in->node.device == RAMFS_DEV_ZERO)) {
    return -EINVAL;
  }
  struct domain *domain = cell_current_domain_internal();
  if (regular(out)) {
    if (to > INT64_MAX - len) { return -75; }
    if (regular(in) && in->node.ino == out->node.ino && in->node.dev_id == out->node.dev_id && from < to + len &&
        to < from + len) {
      return -EINVAL;
    }
    size_t bytes = len;
    rc = cell_file_write_limit(domain, to, &bytes);
    if (rc) { return rc; }
    len = bytes;
  } else if (!dst && out->type != OPEN_SOCKET && !(out->type == OPEN_VFS && out->node.device == RAMFS_DEV_NULL)) {
    return -EINVAL;
  }

  // A bounded bounce page keeps memory use independent of the transfer
  // size. Commit only the bytes accepted by the destination.
  uint64_t pa = pmm_alloc_page();
  if (!pa) { return -12; }
  uint8_t *buf = pmm_phys_to_virt(pa);
  int64_t result = 0;
  bool writing = false;
  uint64_t done = 0;
  while (done < len && done < 1024 * 1024) {
    size_t n = len - done < PAGE_SIZE ? len - done : PAGE_SIZE;
    uint8_t *cursor = buf;
    writing = false;
    if (src) {
      result = cell_pipe_peek_data(src, n, drain, &cursor);
    } else if (in->type == OPEN_SOCKET) {
      result = cell_tcp_transfer(in, buf, n, false, true);
    } else if (in->node.device == RAMFS_DEV_ZERO) {
      kmemset(buf, 0, n);
      result = n;
    } else {
      result = vfs_read(&in->node, from + done, buf, n);
    }
    if (result <= 0) { break; }
    n = result;
    writing = true;
    if (dst) {
      if (!cell_pipe_has_readers(dst)) {
        result = -EPIPE;
        break;
      }
      uint32_t room = cell_pipe_room(dst);
      if (!room) {
        result = -EAGAIN;
        break;
      }
      cursor = buf;
      result = cell_pipe_write_data(dst, n < room ? n : room, fill, &cursor, NULL);
    } else if (out->type == OPEN_SOCKET) {
      result = cell_tcp_transfer(out, buf, n, true, false);
    } else if (out->node.device == RAMFS_DEV_NULL) {
      result = n;
    } else {
      result = vfs_write(&out->node, to + done, buf, n);
      if (!result) { result = -28; }
    }
    if (result <= 0) { break; }
    if (src && kind != TEE) {
      cell_pipe_consume(src, result);
    } else if (in->type == OPEN_SOCKET) {
      cell_tcp_transfer(in, NULL, result, false, false);
    }
    done += result;
    if (kind == TEE || (size_t)result < n) { break; }
  }
  pmm_free_page(pa);
  if (!done) {
    struct open_file *blocked = writing ? out : in;
    if (result == -EAGAIN && !(flags & SPLICE_F_NONBLOCK) && !(blocked->flags & O_NONBLOCK) && frame) {
      return cell_retry_on_io(writing ? out_fd : in_fd, writing, 0, frame);
    }
    if (result == -EPIPE && frame && cell_signal_current(13, frame)) { return CELL_SWITCHED; }
    return result;
  }
  if (regular(in)) { fsnotify_file_event(in, FS_ACCESS); }
  if (regular(out)) { fsnotify_file_event(out, FS_MODIFY); }
  ++domain->io_calls[0];
  ++domain->io_calls[1];
  domain->io_chars[0] += done;
  domain->io_chars[1] += done;
  if (regular(in) && in->node.backend == VFS_EXT2) { domain->io_bytes[0] += done; }
  if (regular(out) && out->node.backend == VFS_EXT2) { domain->io_bytes[1] += done; }
  if (!advance(in, in_ptr, from + done) || !advance(out, out_ptr, to + done)) { return -EFAULT; }
  return done;
}
