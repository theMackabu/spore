#include "abi/linux/shared/layout.h"
#include "abi/linux/shared/message.h"
#include "abi/linux/shared/net/handlers.h"
#include "abi/linux/shared/unix.h"
#include "abi/linux/shared/usercopy.h"
#include "handlers.h"
#include "message_abi.h"
#include "net/net.h"
#include "net/route.h"
#include "net/socket.h"
#include "net/unix.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/memory.h"
#include "proc/poll.h"
#include "proc/signal.h"
#include "proc/thread.h"

enum {
  EMSGSIZE = 90,
  MAX_IOVCNT = 1024,
  SENDMSG_SCRATCH_CAP = 1472,
};

int linux_copy_socket_iov(uint64_t iov_addr, int32_t iovlen, int32_t index, struct iovec64 *out) {
  if (iovlen < 0 || iovlen > MAX_IOVCNT || index < 0 || index >= iovlen || out == NULL) { return -EINVAL; }
  if (iov_addr == 0 || !syscall_user_readable(iov_addr + (uint64_t)index * sizeof(*out), sizeof(*out))) {
    return -EFAULT;
  }
  return vmm_copy_from_user(syscall_active_as(), out, iov_addr + (uint64_t)index * sizeof(*out), sizeof(*out))
           ? 0
           : -EFAULT;
}

static int gather_iovecs(uint64_t iov_addr, int32_t iovlen, uint8_t *dst, size_t cap, uint64_t *total_len,
                         size_t *copied) {
  if (iovlen < 0 || iovlen > MAX_IOVCNT || dst == NULL || total_len == NULL || copied == NULL) { return -EINVAL; }
  if (iovlen > 0 && iov_addr == 0) { return -EFAULT; }
  *total_len = 0;
  *copied = 0;
  for (int32_t i = 0; i < iovlen; ++i) {
    struct iovec64 iov;
    int rc = linux_copy_socket_iov(iov_addr, iovlen, i, &iov);
    if (rc < 0) { return rc; }
    if (iov.len != 0 && !syscall_user_readable(iov.base, iov.len)) { return -EFAULT; }
    if (UINT64_MAX - *total_len < iov.len) { return -EINVAL; }
    *total_len += iov.len;
    if (*copied >= cap || iov.len == 0) { continue; }
    uint64_t room = cap - *copied;
    size_t n = (size_t)(iov.len < room ? iov.len : room);
    if (!vmm_copy_from_user(syscall_active_as(), dst + *copied, iov.base, n)) { return -EFAULT; }
    *copied += n;
  }
  return 0;
}

int64_t sys_sendmsg(struct trap_frame *frame, uint64_t fd, uint64_t msg_addr, uint64_t flags) {
  if (msg_addr == 0 || !syscall_user_readable(msg_addr, sizeof(struct msghdr64))) { return -(int64_t)EFAULT; }
  struct msghdr64 msg;
  if (!vmm_copy_from_user(syscall_active_as(), &msg, msg_addr, sizeof(msg))) { return -(int64_t)EFAULT; }
  int32_t proto = 0;
  bool is_socket = cell_fd_socket_info((int)fd, NULL, &proto);
  if (is_socket && proto == IPPROTO_TCP) {
    int64_t rc = cell_fd_socket_sendmsg((int)fd, msg_addr, (flags & MSG_DONTWAIT) != 0, frame);
    if (rc == -(int64_t)EPIPE && (flags & MSG_NOSIGNAL) == 0 && frame != NULL && cell_signal_current(SIGPIPE, frame)) {
      return CELL_SWITCHED;
    }
    return rc == CELL_SWITCHED ? CELL_SWITCHED : rc;
  }
  struct open_file *file = cell_fd_file(fd);
  if (is_socket && file->type != OPEN_SOCKET && proto == 0 && msg.name == 0) {
    return linux_unix_message(frame, (int)fd, msg_addr, &msg, (uint32_t)flags, true);
  }
  uint8_t tmp[SENDMSG_SCRATCH_CAP];
  uint64_t total_len = 0;
  size_t copied = 0;
  int rc = gather_iovecs(msg.iov, msg.iovlen, tmp, sizeof(tmp), &total_len, &copied);
  if (rc < 0) { return (int64_t)rc; }

  if (file && file->type == OPEN_SOCKET) {
    if (msg.controllen && (file->socket_proto == UNIX_DGRAM_PROTOCOL || file->socket_proto == ROUTE_PROTOCOL)) {
      return -95;
    }
    if (total_len > sizeof(tmp)) { return -EMSGSIZE; }
    return linux_send_datagram(fd, tmp, total_len, msg.name, msg.namelen);
  }
  if (msg.iovlen == 0) { return 0; }
  struct iovec64 first;
  rc = linux_copy_socket_iov(msg.iov, msg.iovlen, 0, &first);
  if (rc < 0) { return (int64_t)rc; }
  return sys_sendto(frame, fd, first.base, first.len, flags, msg.name, msg.namelen);
}

int64_t sys_recvmsg(struct trap_frame *frame, uint64_t fd, uint64_t msg_addr, uint64_t flags) {
  if (msg_addr == 0 || !syscall_user_readable(msg_addr, sizeof(struct msghdr64)) ||
      !syscall_user_writable(msg_addr, sizeof(struct msghdr64))) {
    return -(int64_t)EFAULT;
  }
  int32_t proto = 0;
  struct open_file *file = cell_fd_file(fd);
  if (file && file->type == OPEN_SOCKET) {
    int64_t rc = cell_fd_socket_recvmsg((int)fd, msg_addr, (uint32_t)flags, (flags & MSG_DONTWAIT) != 0, frame);
    return rc == CELL_SWITCHED ? CELL_SWITCHED : rc;
  }
  struct msghdr64 msg;
  if (!vmm_copy_from_user(syscall_active_as(), &msg, msg_addr, sizeof(msg))) { return -(int64_t)EFAULT; }
  if (cell_fd_socket_info((int)fd, NULL, &proto) && proto == 0) {
    int64_t rc = linux_unix_message(frame, (int)fd, msg_addr, &msg, (uint32_t)flags, false);
    return rc == CELL_SWITCHED ? CELL_SWITCHED : rc;
  }
  struct iovec64 iov;
  int rc_iov = linux_copy_socket_iov(msg.iov, msg.iovlen, 0, &iov);
  if (rc_iov < 0) { return (int64_t)rc_iov; }
  int64_t rc = sys_recvfrom(frame, fd, iov.base, iov.len, flags, msg.name, msg_addr + 8);
  if (rc >= 0) {
    msg.flags = 0;
    (void)vmm_copy_to_user(syscall_active_as(), msg_addr, &msg, sizeof(msg));
  }
  return rc;
}

struct mmsghdr64 {
  struct msghdr64 header;
  uint32_t length, pad;
};
static_assert(sizeof(struct mmsghdr64) == 64);

int64_t sys_sendmmsg(struct trap_frame *frame, int fd, uint64_t vec, unsigned count, unsigned flags) {
  struct open_file *file = cell_fd_file(fd);
  if (!file) { return -EBADF; }
  if (file->type != OPEN_SOCKET && file->type != OPEN_UNIX_STREAM) { return -88; }
  if (count > MAX_IOVCNT) { count = MAX_IOVCNT; }
  unsigned done = 0;
  while (done < count) {
    uint64_t addr = vec + done * sizeof(struct mmsghdr64);
    uint64_t dest = addr + offsetof(struct mmsghdr64, length);
    if (!syscall_user_writable(dest, 4)) { return done ? (int)done : -EFAULT; }
    int64_t rc = sys_sendmsg(NULL, fd, addr, flags);
    if (rc < 0) {
      if (done) { break; }
      if (rc == -11 && !(flags & MSG_DONTWAIT) && !(file->flags & 04000)) {
        return cell_retry_on_io(fd, true, file->so_sndtimeo_ticks, frame);
      }
      if (rc == -EPIPE && !(flags & MSG_NOSIGNAL) && cell_signal_current(SIGPIPE, frame)) { return CELL_SWITCHED; }
      return rc;
    }
    uint32_t len = rc;
    if (!vmm_copy_to_user(syscall_active_as(), dest, &len, 4)) { return done ? (int)done : -EFAULT; }
    ++done;
  }
  return done;
}

// The saved cursor belongs to the receiving domain. A wakeup can run in
// another task, including the sender, so never use the current task's mm.
int linux_receive_batch(struct domain *domain, struct thread_wait *w) {
  constexpr unsigned WAITFORONE = 0x10000;
  struct open_file *file = w->held_file;
  int error = 0;
  while (w->batch_done < w->batch_count) {
    uint64_t addr = w->batch_addr + w->batch_done * sizeof(struct mmsghdr64);
    if (!cell_domain_ensure_user_range(domain, addr, sizeof(struct mmsghdr64), VMM_ACCESS_WRITE)) {
      error = -EFAULT;
      break;
    }
    uint32_t flags = w->batch_flags & ~WAITFORONE;
    bool nonblock = (flags & MSG_DONTWAIT) || (file->flags & 04000) || (w->batch_done && (w->batch_flags & WAITFORONE));
    int64_t rc;
    if (file->type == OPEN_UNIX_STREAM) {
      rc = linux_unix_transfer(domain, file, addr, flags, false, NULL);
    } else {
      struct socket_user_message msg;
      if (linux_read_socket_message(domain, addr, &msg)) {
        error = -EFAULT;
        break;
      }
      rc = socket_recvmsg_to_iov(domain, file, addr, msg.iov, msg.iovlen, msg.name, msg.namelen_addr,
                                 nonblock ? (flags & ~0x100u) : flags);
    }
    if (rc < 0) {
      if (rc == -11 && !nonblock && (!w->has_deadline || cell_uptime_ticks() < w->deadline_tick)) {
        return CELL_SWITCHED;
      }
      error = (int)rc;
      break;
    }
    uint32_t len = rc;
    if (!vmm_copy_to_user(cell_domain_as(domain), addr + offsetof(struct mmsghdr64, length), &len, sizeof(len))) {
      error = -EFAULT;
      break;
    }
    ++w->batch_done;
    if (w->batch_timeout && cell_uptime_us() >= w->batch_until_us) { break; }
  }
  if (w->batch_done && w->batch_timeout) {
    uint64_t now = cell_uptime_us();
    uint64_t left = w->batch_until_us > now ? w->batch_until_us - now : 0;
    struct timespec64 remaining = {left / 1000000, left % 1000000 * 1000};
    if (!vmm_copy_to_user(cell_domain_as(domain), w->batch_timeout, &remaining, sizeof(remaining))) { return -EFAULT; }
  }
  return w->batch_done ? (int)w->batch_done : error;
}

int64_t sys_recvmmsg(struct trap_frame *frame, int fd, uint64_t vec, unsigned count, unsigned flags, uint64_t timeout) {
  struct open_file *file = cell_fd_file(fd);
  if (!file) { return -EBADF; }
  if (file->type != OPEN_SOCKET && file->type != OPEN_UNIX_STREAM) { return -88; }
  if (file->type == OPEN_UNIX_STREAM && !file->unix_connected) { return -ENOTCONN; }
  struct thread_wait w = {.reason = WAIT_RECVMMSG,
                          .target = fd,
                          .held_file = file,
                          .batch_addr = vec,
                          .batch_count = count > MAX_IOVCNT ? MAX_IOVCNT : count,
                          .batch_flags = flags,
                          .batch_timeout = timeout};
  if (timeout) {
    struct timespec64 ts;
    if (!syscall_user_writable(timeout, sizeof(ts)) ||
        !vmm_copy_from_user(syscall_active_as(), &ts, timeout, sizeof(ts))) {
      return -EFAULT;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) { return -EINVAL; }
    uint64_t start = cell_uptime_us(), fraction = (ts.tv_nsec + 999) / 1000;
    w.batch_until_us = (uint64_t)ts.tv_sec > (UINT64_MAX - start - fraction) / 1000000
                         ? UINT64_MAX
                         : start + (uint64_t)ts.tv_sec * 1000000 + fraction;
    w.has_deadline = true;
    w.deadline_tick = w.batch_until_us / 10000 + (w.batch_until_us % 10000 != 0);
    if (!ts.tv_sec && !ts.tv_nsec) { w.batch_flags |= MSG_DONTWAIT; }
  }
  if (file->so_rcvtimeo_ticks && (!w.has_deadline || cell_uptime_ticks() + file->so_rcvtimeo_ticks < w.deadline_tick)) {
    w.has_deadline = true;
    w.deadline_tick = cell_uptime_ticks() + file->so_rcvtimeo_ticks;
  }
  net_poll();
  int result = linux_receive_batch(cell_current_domain_internal(), &w);
  if (result != CELL_SWITCHED) { return result; }
  cell_retain_open_file(file);
  return cell_block_current(frame, w);
}
