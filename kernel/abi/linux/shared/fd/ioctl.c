#include "abi/linux/shared/usercopy.h"
#include "drivers/serial.h"
#include "drivers/virtio_net.h"
#include "fs/notify.h"
#include "handlers.h"
#include "net/namespace.h"
#include "proc/capabilities.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/limits.h"
#include "proc/pid_namespace.h"
#include "tty/pty.h"
#include "tty/tty.h"

#include <stdint.h>

enum {
  EFAULT = 14,
  EINVAL = 22,
  ENOTTY = 25,
  O_NONBLOCK = 04000,
  TCGETS = 0x5401,
  TCSETS = 0x5402,
  TCSETSW = 0x5403,
  TCSETSF = 0x5404,
  TCGETS2 = 0x802c542a,
  TCSETS2 = 0x402c542b,
  TCSETSW2 = 0x402c542c,
  TCSETSF2 = 0x402c542d,
  TCSBRK = 0x5409,
  TCXONC = 0x540A,
  TCFLSH = 0x540B,
  SIOCGIFFLAGS = 0x8913,
  SIOCSIFFLAGS = 0x8914,
  SIOCGIFINDEX = 0x8933,
  SIOCGIFTXQLEN = 0x8942,
  TIOCGWINSZ = 0x5413,
  TIOCSWINSZ = 0x5414,
  TIOCGPGRP = 0x540F,
  TIOCSPGRP = 0x5410,
  TIOCSCTTY = 0x540E,
  TIOCGPTN = 0x80045430,
  TIOCSPTLCK = 0x40045431,
  TIOCGPTLCK = 0x80045439,
  TIOCGPTPEER = 0x5441,
  TIOCOUTQ = 0x5411,
  SIOCOUTQNSD = 0x894b,
  TIOCSTI = 0x5412,
  FIONREAD = 0x541B,
  TIOCPKT = 0x5420,
  TIOCNOTTY = 0x5422,
  TIOCGSID = 0x5429,
  FIONBIO = 0x5421,
  FIONCLEX = 0x5450,
  FIOCLEX = 0x5451,
  FD_CLOEXEC = 1,
  NCCS = 19,
  B38400 = 0000017,
  I32_MAX = 2147483647,
};

struct termios64 {
  uint32_t c_iflag;
  uint32_t c_oflag;
  uint32_t c_cflag;
  uint32_t c_lflag;
  uint8_t c_line;
  uint8_t c_cc[NCCS];
};

_Static_assert(sizeof(struct termios64) == 36, "linux arm64 TCGETS termios ABI size");

struct termios2_64 {
  struct termios64 base;
  uint32_t c_ispeed;
  uint32_t c_ospeed;
};

_Static_assert(sizeof(struct termios2_64) == 44, "linux arm64 TCGETS2 termios2 ABI size");

struct winsize64 {
  uint16_t ws_row;
  uint16_t ws_col;
  uint16_t ws_xpixel;
  uint16_t ws_ypixel;
};

static int64_t require_tty_fd(uint64_t fd) {
  int tty = cell_fd_is_tty((int)fd);
  if (tty < 0) { return tty; }
  return tty != 0 ? 0 : -(int64_t)ENOTTY;
}

static struct open_file *fd_file(uint64_t fd) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL || fd >= MAX_FDS) { return NULL; }
  return cell_file_at(domain, fd);
}

static uint8_t tty_erase_char(struct open_file *file) {
  return file != NULL && file->type == OPEN_PTY ? cell_pty_erase_char(file) : cell_tty_erase_char();
}

static void fill_termios(struct open_file *file, struct termios64 *tio) {
  *tio = (struct termios64){
    .c_iflag = 0,
    .c_oflag = file != NULL && file->type == OPEN_PTY ? cell_pty_oflag(file) : cell_tty_oflag(),
    .c_cflag = B38400,
    .c_lflag = file != NULL && file->type == OPEN_PTY ? cell_pty_lflag(file) : cell_tty_lflag(),
    .c_line = 0,
    .c_cc = {0},
  };
  tio->c_cc[0] = 3;
  tio->c_cc[2] = tty_erase_char(file);
  tio->c_cc[3] = 21;
  tio->c_cc[4] = 4;
  tio->c_cc[5] = 0;
  tio->c_cc[6] = 1;
  tio->c_cc[10] = file && file->type == OPEN_PTY ? cell_pty_suspend_char(file) : cell_tty_suspend_char();
}

static void apply_termios(struct open_file *file, const struct termios64 *tio, bool flush_input) {
  if (file != NULL && file->type == OPEN_PTY) {
    cell_pty_set_oflag(file, tio->c_oflag);
    cell_pty_set_lflag(file, tio->c_lflag, flush_input);
    cell_pty_set_erase_char(file, tio->c_cc[2]);
    cell_pty_set_suspend_char(file, tio->c_cc[10]);
  } else {
    cell_tty_set_oflag(tio->c_oflag);
    cell_tty_set_lflag(tio->c_lflag, flush_input);
    cell_tty_set_erase_char(tio->c_cc[2]);
    cell_tty_set_suspend_char(tio->c_cc[10]);
  }
}

static int64_t interface_ioctl(uint64_t fd, uint32_t request, uint64_t arg) {
  struct open_file *file = fd_file(fd);
  if (!file) { return -9; }
  if (file->type != OPEN_SOCKET && file->type != OPEN_UNIX_STREAM) { return -ENOTTY; }
  char name[16];
  if (!syscall_user_readable(arg, sizeof(name)) || !vmm_copy_from_user(syscall_active_as(), name, arg, sizeof(name))) {
    return -EFAULT;
  }
  bool lo = !__builtin_memcmp(name, "lo", 3);
  if (!lo && (file->net_ns || __builtin_memcmp(name, "eth0", 5))) { return -19; }
  uint64_t value = arg + sizeof(name);
  if (request == SIOCGIFINDEX || request == SIOCGIFTXQLEN) {
    int32_t index = request == SIOCGIFINDEX ? (lo ? 1 : 2) : (lo ? 0 : VIRTIO_NET_QUEUE_SIZE);
    return syscall_user_writable(value, sizeof(index)) &&
               vmm_copy_to_user(syscall_active_as(), value, &index, sizeof(index))
             ? 0
             : -EFAULT;
  }
  if (!lo && request != SIOCGIFFLAGS) { return -95; }
  struct net_namespace *ns = file->net_ns;
  constexpr uint16_t up = 1, loopback = 8, running = 64;
  uint16_t flags = (lo ? loopback : 0x1002) | (!ns || ns->lo_up ? up | running : 0);
  if (request == SIOCGIFFLAGS) {
    return syscall_user_writable(value, sizeof(flags)) &&
               vmm_copy_to_user(syscall_active_as(), value, &flags, sizeof(flags))
             ? 0
             : -EFAULT;
  }
  if (!cell_ns_capable(ns ? ns->owner : NULL, CAP_NET_ADMIN)) { return -1; }
  if (!syscall_user_readable(value, sizeof(flags)) ||
      !vmm_copy_from_user(syscall_active_as(), &flags, value, sizeof(flags))) {
    return -EFAULT;
  }
  if ((flags & ~(up | loopback | running)) || (!ns && !(flags & up))) { return -95; }
  if (ns) {
    ns->lo_up = (flags & up) != 0;
    if (ns->lo_up) { ns->lo_address = true; }
  }
  return 0;
}

int64_t sys_ioctl(uint64_t fd, uint64_t request, uint64_t arg) {
  uint32_t req = (uint32_t)request;
  struct open_file *anon = fd_file(fd);
  if (anon && anon->type == OPEN_ANON && req != FIONBIO && req != FIOCLEX && req != FIONCLEX)
    return anon->anon.ops->ioctl ? anon->anon.ops->ioctl(anon, req, arg) : -ENOTTY;
  if (req == SIOCGIFTXQLEN || req == SIOCGIFINDEX || req == SIOCGIFFLAGS || req == SIOCSIFFLAGS) {
    return interface_ioctl(fd, req, arg);
  }
  if (req == TIOCGPTN) {
    struct open_file *file = fd_file(fd);
    if (file == NULL || !cell_pty_is_master(file)) { return -(int64_t)ENOTTY; }
    int id = cell_pty_id(file);
    return syscall_user_writable(arg, sizeof(id)) && vmm_copy_to_user(syscall_active_as(), arg, &id, sizeof(id))
             ? 0
             : -(int64_t)EFAULT;
  }
  if (req == TIOCSPTLCK) {
    struct open_file *file = fd_file(fd);
    if (file == NULL || !cell_pty_is_master(file)) { return -(int64_t)ENOTTY; }
    int locked = 0;
    if (!syscall_user_readable(arg, sizeof(locked)) ||
        !vmm_copy_from_user(syscall_active_as(), &locked, arg, sizeof(locked))) {
      return -(int64_t)EFAULT;
    }
    int rc = cell_pty_set_locked(file, locked);
    return rc == 0 ? 0 : (int64_t)rc;
  }
  if (req == TIOCGPTLCK) {
    struct open_file *file = fd_file(fd);
    if (file == NULL || !cell_pty_is_master(file)) { return -(int64_t)ENOTTY; }
    int locked = cell_pty_unlocked(file) ? 0 : 1;
    return syscall_user_writable(arg, sizeof(locked)) &&
               vmm_copy_to_user(syscall_active_as(), arg, &locked, sizeof(locked))
             ? 0
             : -(int64_t)EFAULT;
  }
  if (req == TIOCGPTPEER) {
    struct open_file *file = fd_file(fd);
    if (file == NULL || !cell_pty_is_master(file)) { return -(int64_t)ENOTTY; }
    return cell_pty_open_peer(file, (uint32_t)arg);
  }
  if (req == SIOCOUTQNSD || req == TIOCOUTQ) {
    struct open_file *file = fd_file(fd);
    if (!file) { return -9; }
    if (file->type == OPEN_SOCKET && file->socket_proto == 6) {
      // TCP submits each accepted segment before returning. Only unacknowledged bytes remain.
      uint32_t queued = req == SIOCOUTQNSD ? 0 : file->tcp_tx_bytes;
      return syscall_user_writable(arg, sizeof(queued)) &&
                 vmm_copy_to_user(syscall_active_as(), arg, &queued, sizeof(queued))
               ? 0
               : -EFAULT;
    }
    if (req == SIOCOUTQNSD) { return -ENOTTY; }
  }
  if (req == FIONREAD || req == TIOCOUTQ) {
    struct open_file *instance = fd_file(fd);
    if (req == FIONREAD && instance && instance->type == OPEN_INOTIFY) {
      int bytes = (int)inotify_bytes(instance);
      return syscall_user_writable(arg, sizeof(bytes)) &&
                 vmm_copy_to_user(syscall_active_as(), arg, &bytes, sizeof(bytes))
               ? 0
               : -EFAULT;
    }
    int64_t tty = require_tty_fd(fd);
    if (tty != 0) { return tty; }
    struct open_file *file = fd_file(fd);
    int queued = 0;
    if (file != NULL && file->type == OPEN_PTY) {
      uint64_t value = req == FIONREAD ? cell_pty_read_available(file) : cell_pty_write_pending(file);
      queued = value > I32_MAX ? I32_MAX : (int)value;
    } else if (req == FIONREAD) {
      queued = (int)cell_tty_read_available();
    }
    return syscall_user_writable(arg, sizeof(queued)) &&
               vmm_copy_to_user(syscall_active_as(), arg, &queued, sizeof(queued))
             ? 0
             : -(int64_t)EFAULT;
  }
  if (req == TIOCGSID) {
    int64_t tty = require_tty_fd(fd);
    if (tty != 0) { return tty; }
    struct domain *domain = cell_current_domain_internal();
    int sid = domain == NULL ? 1 : domain->session_id;
    return syscall_user_writable(arg, sizeof(sid)) && vmm_copy_to_user(syscall_active_as(), arg, &sid, sizeof(sid))
             ? 0
             : -(int64_t)EFAULT;
  }
  if (req == TIOCPKT) { return require_tty_fd(fd); }
  if (req == TIOCNOTTY) {
    int64_t rc = require_tty_fd(fd);
    if (!rc) { cell_current_domain_internal()->controlling_tty = 0; }
    return rc;
  }
  if (req == TCFLSH) {
    int64_t rc = require_tty_fd(fd);
    if (rc) { return rc; }
    enum { INPUT = 0, OUTPUT = 1, BOTH = 2 };
    if (arg > BOTH) { return -EINVAL; }
    struct open_file *file = fd_file(fd);
    if (!file) { return -9; }
    if (file->type == OPEN_PTY) {
      cell_pty_flush(file, arg != OUTPUT, arg != INPUT);
    } else if (arg != OUTPUT) {
      cell_tty_flush_input();
    }
    return 0;
  }
  if (req == TCSBRK || req == TCXONC) { return require_tty_fd(fd); }
  if (req == TIOCSTI) { return -(int64_t)EINVAL; }
  if (req == TIOCSCTTY) {
    int64_t tty = require_tty_fd(fd);
    if (tty != 0) { return tty; }
    struct open_file *file = fd_file(fd);
    struct domain *domain = cell_current_domain_internal();
    if (file != NULL && file->type == OPEN_PTY && domain != NULL && domain->pgrp_id > 0) {
      int rc = cell_pty_set_foreground_pgrp(file, domain->pgrp_id);
      if (rc < 0) { return rc; }
      domain->controlling_tty = file->pty_id + 1;
    } else if (domain) {
      domain->controlling_tty = -1;
    }
    return 0;
  }
  if (req == TIOCGPGRP) {
    int64_t tty = require_tty_fd(fd);
    if (tty != 0) { return tty; }
    struct open_file *file = fd_file(fd);
    int pgrp = file != NULL && file->type == OPEN_PTY ? cell_pty_foreground_pgrp(file) : cell_tty_foreground_pgrp();
    pgrp = pidns_self_view(pgrp);
    return syscall_user_writable(arg, sizeof(pgrp)) && vmm_copy_to_user(syscall_active_as(), arg, &pgrp, sizeof(pgrp))
             ? 0
             : -(int64_t)EFAULT;
  }
  if (req == TIOCSPGRP) {
    int64_t tty = require_tty_fd(fd);
    if (tty != 0) { return tty; }
    int pgrp = 0;
    if (!syscall_user_readable(arg, sizeof(pgrp)) ||
        !vmm_copy_from_user(syscall_active_as(), &pgrp, arg, sizeof(pgrp))) {
      return -(int64_t)EFAULT;
    }
    struct open_file *file = fd_file(fd);
    pgrp = pidns_global(pidns_current(), pgrp);
    if (pgrp <= 0 || (pidns_current() && (!file || file->type != OPEN_PTY))) { return -1; }
    int rc = file != NULL && file->type == OPEN_PTY ? cell_pty_set_foreground_pgrp(file, pgrp)
                                                    : cell_tty_set_foreground_pgrp(pgrp);
    return rc == 0 ? 0 : (int64_t)rc;
  }
  if (req == TIOCGWINSZ) {
    int64_t tty = require_tty_fd(fd);
    if (tty != 0) { return tty; }
    uint16_t rows = 0;
    uint16_t cols = 0;
    struct open_file *file = fd_file(fd);
    if (file != NULL && file->type == OPEN_PTY) {
      cell_pty_get_winsize(file, &rows, &cols);
    } else {
      serial_get_winsize(&rows, &cols);
    }
    struct winsize64 ws = {
      .ws_row = rows,
      .ws_col = cols,
      .ws_xpixel = 0,
      .ws_ypixel = 0,
    };
    return syscall_user_writable(arg, sizeof(ws)) && vmm_copy_to_user(syscall_active_as(), arg, &ws, sizeof(ws))
             ? 0
             : -(int64_t)EFAULT;
  }
  if (req == TIOCSWINSZ) {
    int64_t tty = require_tty_fd(fd);
    if (tty != 0) { return tty; }
    struct winsize64 ws;
    if (!syscall_user_readable(arg, sizeof(ws)) || !vmm_copy_from_user(syscall_active_as(), &ws, arg, sizeof(ws))) {
      return -(int64_t)EFAULT;
    }
    struct open_file *file = fd_file(fd);
    if (file != NULL && file->type == OPEN_PTY) { cell_pty_set_winsize(file, ws.ws_row, ws.ws_col); }
    return 0;
  }
  if (req == FIONBIO) {
    int on = 0;
    if (!syscall_user_readable(arg, sizeof(on)) || !vmm_copy_from_user(syscall_active_as(), &on, arg, sizeof(on))) {
      return -(int64_t)EFAULT;
    }
    int flags = cell_fd_get_flags((int)fd);
    if (flags < 0) { return flags; }
    if (on != 0) {
      flags |= O_NONBLOCK;
    } else {
      flags &= ~O_NONBLOCK;
    }
    return cell_fd_set_flags((int)fd, flags);
  }
  if (req == FIOCLEX || req == FIONCLEX) {
    int flags = cell_fd_get_fd_flags((int)fd);
    if (flags < 0) { return flags; }
    if (req == FIOCLEX) {
      flags |= FD_CLOEXEC;
    } else {
      flags &= ~FD_CLOEXEC;
    }
    return cell_fd_set_fd_flags((int)fd, flags);
  }
  if (req == TCGETS || req == TCGETS2) {
    int64_t tty = require_tty_fd(fd);
    if (tty) { return tty; }
    struct termios2_64 tio = {.c_ispeed = 38400, .c_ospeed = 38400};
    fill_termios(fd_file(fd), &tio.base);
    size_t size = req == TCGETS2 ? sizeof(tio) : sizeof(tio.base);
    return syscall_user_writable(arg, size) && vmm_copy_to_user(syscall_active_as(), arg, &tio, size) ? 0 : -EFAULT;
  }
  bool extended = req == TCSETS2 || req == TCSETSW2 || req == TCSETSF2;
  if (extended || req == TCSETS || req == TCSETSW || req == TCSETSF) {
    int64_t tty = require_tty_fd(fd);
    if (tty) { return tty; }
    struct termios2_64 tio;
    size_t size = extended ? sizeof(tio) : sizeof(tio.base);
    if (!syscall_user_readable(arg, size) || !vmm_copy_from_user(syscall_active_as(), &tio, arg, size)) {
      return -EFAULT;
    }
    apply_termios(fd_file(fd), &tio.base, req == TCSETSF || req == TCSETSF2);
    return 0;
  }
  cell_note_unsupported_ioctl(req);
  return -(int64_t)EINVAL;
}
