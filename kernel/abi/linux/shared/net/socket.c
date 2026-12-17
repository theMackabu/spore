#include "abi/linux/shared/fs/path.h"
#include "abi/linux/shared/usercopy.h"
#include "handlers.h"
#include "socket_abi.h"

#include "lib/mem.h"
#include "net/net.h"
#include "net/route.h"
#include "net/socket.h"
#include "net/unix.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/io.h"
#include "proc/policy.h"
#include "proc/signal.h"
#include "proc/thread.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  AT_FDCWD = -100,
  AF_UNSPEC = 0,
  SOCK_STREAM = 1,
  SOCK_DGRAM = 2,
  EPERM = 1,
  EAFNOSUPPORT = 97,
  EPROTONOSUPPORT = 93,
  SOCK_SEQPACKET = 5,
  O_NONBLOCK = 04000,
  O_CLOEXEC = 02000000,
};

struct sockaddr_un64 {
  uint16_t sun_family;
  char sun_path[108];
};

struct inet_address {
  net_ip_t ip;
  uint16_t port;
};

static int read_inet(struct open_file *file, uint64_t addr, uint64_t len, bool bind, struct inet_address *out) {
  if (!file || file->type != OPEN_SOCKET) return -EBADF;
  if (file->socket_proto != IPPROTO_TCP && file->socket_proto != IPPROTO_UDP && file->socket_proto != IPPROTO_ICMP)
    return -EINVAL;
  struct {
    uint16_t family, port;
    uint32_t word;
    uint8_t address[16];
    uint32_t scope;
  } sa = {0};
  unsigned bytes = len > sizeof(sa) ? sizeof(sa) : len;
  if (bytes < 16) return -EINVAL;
  if (!syscall_user_readable(addr, bytes) || !vmm_copy_from_user(syscall_active_as(), &sa, addr, bytes)) return -EFAULT;
  out->port = __builtin_bswap16(sa.port);
  if (sa.family == AF_INET6) {
    if (!file->inet6 || bytes < 24) return -EINVAL;
    out->ip = net_from_v6(sa.address);
    if (!out->ip && !bind) out->ip = NET_LOOP6;
    if (!net_is_v6(out->ip) && out->ip && file->v6only) return bind ? -EINVAL : -101;
    if (bind && net_is_v6(out->ip) && out->ip != NET_LOOP6 && out->ip != NET_LOCAL6) return -99;
  } else if (sa.family == AF_INET) {
    if (file->inet6 && (bind || file->v6only)) return -EAFNOSUPPORT;
    out->ip = sa.word;
  } else return -EAFNOSUPPORT;
  return 0;
}

static int finish_socket_fd(int fd, uint64_t type);
static int inet_socket(uint64_t domain, uint64_t type, uint8_t protocol) {
  int fd = cell_fd_socket_create(protocol);
  if (fd >= 0) cell_fd_file(fd)->inet6 = domain == AF_INET6;
  return finish_socket_fd(fd, type);
}

static bool copy_sockaddr_family(uint64_t addr, uint64_t len, uint16_t *family) {
  if (addr == 0 || len < sizeof(uint16_t) || !syscall_user_readable(addr, sizeof(uint16_t))) { return false; }
  return vmm_copy_from_user(syscall_active_as(), family, addr, sizeof(*family));
}

static int unix_address(uint64_t addr, uint64_t len, char path[CELL_PATH_MAX], struct unix_name *name) {
  struct sockaddr_un64 sa = {0};
  if (len < 3 || len > sizeof(sa)) { return -EINVAL; }
  if (!syscall_user_readable(addr, len) || !vmm_copy_from_user(syscall_active_as(), &sa, addr, len)) { return -EFAULT; }
  if (sa.sun_family != AF_UNIX) { return -EINVAL; }
  *name = (struct unix_name){.len = len - 2};
  kmemcpy(name->bytes, sa.sun_path, name->len);
  if (!name->bytes[0]) { return 0; }
  name->len = kstrlen(name->bytes) + 1;
  return (int)syscall_resolve_path_at(AT_FDCWD, name->bytes, path, CELL_PATH_MAX);
}

static int finish_socket_fd(int fd, uint64_t type) {
  if (fd < 0) { return fd; }
  if ((type & O_NONBLOCK) != 0) {
    int rc = cell_fd_set_flags(fd, O_NONBLOCK);
    if (rc < 0) { return rc; }
  }
  if ((type & O_CLOEXEC) != 0) {
    int rc = cell_fd_set_fd_flags(fd, FD_CLOEXEC);
    if (rc < 0) { return rc; }
  }
  return fd;
}

int64_t sys_socket(uint64_t domain, uint64_t type, uint64_t protocol) {
  uint64_t base_type = type & 0xf;
  if ((type & ~(uint64_t)(0xf | O_NONBLOCK | O_CLOEXEC)) != 0) { return -(int64_t)EINVAL; }
  if (domain == PACKET_FAMILY) return finish_socket_fd(packet_open(base_type, protocol), type);
  if (domain == ROUTE_FAMILY) {
    if ((base_type != 3 && base_type != SOCK_DGRAM) || (protocol && protocol != NETLINK_SOCK_DIAG)) {
      return -EPROTONOSUPPORT;
    }
    int fd = cell_fd_socket_create(ROUTE_PROTOCOL);
    if (fd >= 0) {
      struct open_file *file = cell_fd_file(fd);
      file->route_type = base_type;
      file->route_protocol = protocol;
    }
    return finish_socket_fd(fd, type);
  }
  if (domain == AF_UNIX) {
    if (base_type == SOCK_DGRAM && !protocol) {
      return finish_socket_fd(cell_fd_socket_create(UNIX_DGRAM_PROTOCOL), type);
    }
    if (base_type != SOCK_STREAM || protocol != 0) { return -(int64_t)EPROTONOSUPPORT; }
    return finish_socket_fd(cell_fd_socket_unix(), type);
  }
  if (domain != AF_INET && domain != AF_INET6) { return -(int64_t)EAFNOSUPPORT; }
  if (base_type == SOCK_STREAM) {
    if (protocol == 0) { protocol = IPPROTO_TCP; }
    if (protocol != IPPROTO_TCP) { return -(int64_t)EPROTONOSUPPORT; }
    return inet_socket(domain, type, protocol);
  }
  if (base_type != SOCK_DGRAM) { return -(int64_t)EPROTONOSUPPORT; }
  if (protocol == 0) { protocol = IPPROTO_UDP; }
  if (protocol != IPPROTO_UDP && (protocol != IPPROTO_ICMP || domain == AF_INET6)) { return -(int64_t)EPROTONOSUPPORT; }
  return inet_socket(domain, type, protocol);
}

int64_t sys_socketpair(uint64_t domain, uint64_t type, uint64_t protocol, uint64_t sv) {
  uint64_t base_type = type & 0xf;
  int flags = (int)(type & (O_NONBLOCK | O_CLOEXEC));
  if ((type & ~(uint64_t)(0xf | O_NONBLOCK | O_CLOEXEC)) != 0) { return -(int64_t)EINVAL; }
  if (domain != AF_UNIX) { return -(int64_t)EAFNOSUPPORT; }
  if ((base_type != SOCK_STREAM && base_type != SOCK_SEQPACKET && base_type != SOCK_DGRAM) || protocol != 0) {
    return -(int64_t)EPROTONOSUPPORT;
  }
  if (sv == 0 || !syscall_user_writable(sv, sizeof(int32_t) * 2)) { return -(int64_t)EFAULT; }
  return base_type == SOCK_DGRAM ? cell_fd_unix_dgram_pair(flags, sv)
                                 : cell_fd_socketpair_unix(sv, flags, base_type == SOCK_SEQPACKET);
}

int64_t sys_bind(uint64_t fd, uint64_t addr, uint64_t len) {
  uint16_t family = 0;
  if (!copy_sockaddr_family(addr, len, &family)) { return -(int64_t)EINVAL; }
  struct open_file *file = cell_fd_file(fd);
  if (file && file->type == OPEN_SOCKET && file->socket_proto == PACKET_PROTOCOL) {
    struct link_address sa;
    if (len < sizeof(sa)) return -EINVAL;
    if (!syscall_user_readable(addr, sizeof(sa)) || !vmm_copy_from_user(syscall_active_as(), &sa, addr, sizeof(sa)))
      return -EFAULT;
    return packet_bind(file, sa);
  }
  if (file && file->type == OPEN_SOCKET && file->socket_proto == ROUTE_PROTOCOL) {
    struct route_address sa;
    if (len < sizeof(sa) || !syscall_user_readable(addr, sizeof(sa)) ||
        !vmm_copy_from_user(syscall_active_as(), &sa, addr, sizeof(sa))) {
      return -EINVAL;
    }
    return route_bind(file, sa);
  }
  if (family == AF_UNIX) {
    if (!file) { return -EBADF; }
    if (len == sizeof(family)) { return unix_abstract_bind(file, (struct unix_name){0}); }
    char path[CELL_PATH_MAX];
    struct unix_name name;
    int rc = unix_address(addr, len, path, &name);
    if (rc) { return rc; }
    if (!name.bytes[0]) { return unix_abstract_bind(file, name); }
    rc = syscall_may_change_entry(path, false);
    if (rc) { return rc; }
    rc = file->type == OPEN_SOCKET && file->socket_proto == UNIX_DGRAM_PROTOCOL
           ? unix_dgram_bind(file, path, name.bytes)
           : cell_fd_unix_bind((int)fd, path);
    if (!rc) { file->unix_local = name; }
    return rc;
  }
  struct inet_address sa;
  int error = read_inet(file, addr, len, true, &sa);
  if (error) return error;
  if (file && file->type == OPEN_SOCKET && file->net_ns && sa.ip &&
      (!file->net_ns->lo_address || !net_is_loopback_addr(sa.ip))) {
    return -99;
  }
  net_ip_t previous = file->bound_ip;
  file->bound_ip = sa.ip;
  int rc = cell_fd_tcp_bind((int)fd, sa.port);
  if (rc == -EBADF) { rc = cell_fd_udp_bind((int)fd, sa.port); }
  if (rc) file->bound_ip = previous;
  return rc < 0 ? (int64_t)rc : 0;
}

int64_t sys_connect(struct trap_frame *frame, uint64_t fd, uint64_t addr, uint64_t len) {
  uint16_t family = 0;
  if (!copy_sockaddr_family(addr, len, &family)) { return -(int64_t)EINVAL; }
  if (family == AF_UNSPEC) {
    struct open_file *file = cell_fd_file(fd);
    if (file && file->type == OPEN_SOCKET && file->socket_proto == UNIX_DGRAM_PROTOCOL) {
      file->unix_dgram_peer = 0;
      return 0;
    }
    int rc = cell_fd_udp_disconnect((int)fd);
    return rc < 0 ? (int64_t)rc : 0;
  }
  if (family == AF_UNIX) {
    char path[CELL_PATH_MAX];
    struct unix_name name;
    int rc = unix_address(addr, len, path, &name);
    if (rc) { return rc; }
    struct open_file *file = cell_fd_file(fd);
    if (!file) { return -EBADF; }
    if (!name.bytes[0]) {
      bool dgram = file->type == OPEN_SOCKET && file->socket_proto == UNIX_DGRAM_PROTOCOL;
      if (!dgram && file->type != OPEN_UNIX_STREAM) { return -EINVAL; }
      struct open_file *peer = unix_abstract_find(file, &name);
      if (!peer) { return -111; }
      return dgram ? unix_dgram_connect(file, NULL, peer) : cell_fd_unix_connect(fd, NULL, peer);
    }
    rc = syscall_follow_final_links(path);
    if (!rc && file && file->type == OPEN_SOCKET && file->socket_proto == UNIX_DGRAM_PROTOCOL) {
      struct vfs_node node;
      if (!vfs_lookup(path, &node)) { return -2; }
      return syscall_node_access_allowed(&node, 2) ? unix_dgram_connect(file, &node, NULL) : -13;
    }
    return rc ? rc : cell_fd_unix_connect((int)fd, path, NULL);
  }
  struct inet_address sa;
  int error = read_inet(cell_fd_file(fd), addr, len, false, &sa);
  if (error) return error;
  int rc = cell_fd_tcp_connect((int)fd, sa.ip, sa.port, frame);
  if (rc == CELL_SWITCHED) { return CELL_SWITCHED; }
  if (rc != -9) { return (int64_t)rc; }
  if (!cell_egress_allowed(IPPROTO_UDP, sa.ip, sa.port)) { return -(int64_t)EPERM; }
  return cell_fd_udp_connect((int)fd, sa.ip, sa.port);
}

int64_t sys_listen(uint64_t fd, uint64_t backlog) {
  int rc = cell_fd_tcp_listen((int)fd, (int)backlog);
  if (rc == -EBADF) { rc = cell_fd_unix_listen((int)fd, (int)backlog); }
  return rc < 0 ? (int64_t)rc : 0;
}

int64_t sys_accept4(struct trap_frame *frame, uint64_t fd, uint64_t addr, uint64_t addrlen, uint64_t flags) {
  if ((flags & ~(uint64_t)(O_NONBLOCK | O_CLOEXEC)) != 0) { return -(int64_t)EINVAL; }
  int rc = cell_fd_tcp_accept((int)fd, addr, addrlen, (int)flags, frame);
  if (rc == -EBADF) { rc = cell_fd_unix_accept((int)fd, addr, addrlen, (int)flags, frame); }
  return rc == CELL_SWITCHED ? CELL_SWITCHED : (int64_t)rc;
}

int64_t linux_send_datagram(int fd, const void *buf, size_t len, uint64_t addr, uint64_t addrlen) {
  struct open_file *file = cell_fd_file(fd);
  if (!file || file->type != OPEN_SOCKET) { return -EBADF; }
  if (file->socket_proto == PACKET_PROTOCOL) {
    struct link_address sa;
    if (!addr) return packet_send(file, NULL, buf, len);
    if (addrlen < sizeof(sa)) return -EINVAL;
    if (!syscall_user_readable(addr, sizeof(sa)) || !vmm_copy_from_user(syscall_active_as(), &sa, addr, sizeof(sa)))
      return -EFAULT;
    return packet_send(file, &sa, buf, len);
  }
  if (file->socket_proto == UNIX_DGRAM_PROTOCOL && addr) {
    char path[CELL_PATH_MAX];
    struct unix_name name;
    int rc = unix_address(addr, addrlen, path, &name);
    if (rc) { return rc; }
    if (!name.bytes[0]) {
      struct open_file *peer = unix_abstract_find(file, &name);
      return peer ? unix_dgram_send(file, NULL, peer, buf, len) : -111;
    }
    struct vfs_node dest;
    if (!vfs_lookup(path, &dest)) { return -2; }
    if (!syscall_node_access_allowed(&dest, 2)) { return -13; }
    return unix_dgram_send(file, &dest, NULL, buf, len);
  }
  struct inet_address sa = {0};
  if (addr && file->socket_proto == ROUTE_PROTOCOL) {
    struct route_address dest;
    if (addrlen < sizeof(dest) || !syscall_user_readable(addr, sizeof(dest)) ||
        !vmm_copy_from_user(syscall_active_as(), &dest, addr, sizeof(dest))) {
      return -EINVAL;
    }
    if (dest.family != ROUTE_FAMILY || dest.port || dest.groups) { return -95; }
  } else if (addr) {
    int rc = read_inet(file, addr, addrlen, false, &sa);
    if (rc) return rc;
  }
  return cell_fd_dgram_send_kernel(fd, sa.ip, sa.port, buf, len);
}

int64_t sys_sendto(struct trap_frame *frame, uint64_t fd, uint64_t buf, uint64_t len, uint64_t flags, uint64_t addr,
                   uint64_t addrlen) {
  if (!syscall_user_readable(buf, len)) { return -EFAULT; }
  if (!addr) {
    int64_t tcp = cell_fd_tcp_send((int)fd, buf, len, (flags & MSG_DONTWAIT) != 0, frame);
    if (tcp == -EPIPE && !(flags & MSG_NOSIGNAL) && frame && cell_signal_current(SIGPIPE, frame)) {
      return CELL_SWITCHED;
    }
    if (tcp != -EBADF) { return tcp; }
    return cell_fd_write(fd, buf, len, frame);
  }
  uint8_t bytes[CELL_DGRAM_RX_CAP];
  if (len > sizeof(bytes)) { return -90; }
  if (len && !vmm_copy_from_user(syscall_active_as(), bytes, buf, len)) { return -EFAULT; }
  return linux_send_datagram(fd, bytes, len, addr, addrlen);
}

int64_t sys_recvfrom(struct trap_frame *frame, uint64_t fd, uint64_t buf, uint64_t len, uint64_t flags, uint64_t addr,
                     uint64_t addrlen) {
  if (!syscall_user_writable(buf, len)) { return -(int64_t)EFAULT; }
  int64_t rc =
    cell_fd_socket_recv((int)fd, buf, len, (uint32_t)flags, (flags & MSG_DONTWAIT) != 0, frame, addr, addrlen);
  return rc == CELL_SWITCHED ? CELL_SWITCHED : rc;
}

int64_t sys_socket_name(uint64_t fd, uint64_t addr, uint64_t addrlen, bool peer) {
  if (addr == 0 || addrlen == 0 || !syscall_user_writable(addrlen, sizeof(uint32_t))) { return -(int64_t)EFAULT; }
  struct open_file *file = cell_fd_file(fd);
  if (!file) { return -EBADF; }
  if (file->type == OPEN_UNIX_STREAM || file->type == OPEN_UNIX_LISTENER ||
      (file->type == OPEN_SOCKET && file->socket_proto == UNIX_DGRAM_PROTOCOL)) {
    const struct unix_name *name = &file->unix_local;
    if (file->type == OPEN_SOCKET) {
      name = unix_dgram_name(file, peer);
    } else if (peer) {
      name = file->unix_connected ? &file->unix_peer : NULL;
    }
    if (!name) { return -ENOTCONN; }
    return unix_copy_name(cell_current_domain_internal(), name, addr, addrlen) ? 0 : -EFAULT;
  }
  if (file->type == OPEN_SOCKET && file->socket_proto == PACKET_PROTOCOL) {
    if (peer) return -ENOTCONN;
    uint32_t n, actual = sizeof(file->packet_address);
    if (!vmm_copy_from_user(syscall_active_as(), &n, addrlen, 4)) return -EFAULT;
    if (n > actual) n = actual;
    return syscall_user_writable(addr, n) && vmm_copy_to_user(syscall_active_as(), addr, &file->packet_address, n) &&
               vmm_copy_to_user(syscall_active_as(), addrlen, &actual, 4)
             ? 0
             : -EFAULT;
  }
  if (file->type == OPEN_SOCKET && file->socket_proto == ROUTE_PROTOCOL) {
    struct route_address nl = {.family = ROUTE_FAMILY, .port = peer ? 0 : file->route_pid};
    const void *result = &nl;
    uint32_t size, actual = sizeof(nl);
    if (!vmm_copy_from_user(syscall_active_as(), &size, addrlen, sizeof(size))) { return -EFAULT; }
    if (size > actual) { size = actual; }
    return syscall_user_writable(addr, size) && vmm_copy_to_user(syscall_active_as(), addr, result, size) &&
               vmm_copy_to_user(syscall_active_as(), addrlen, &actual, sizeof(actual))
             ? 0
             : -EFAULT;
  }
  net_ip_t ip = 0;
  uint16_t port = 0;
  if (peer) {
    if (!cell_fd_socket_peer_addr((int)fd, &ip, &port)) { return -ENOTCONN; }
  } else if (!cell_fd_socket_local_addr((int)fd, &ip, &port)) {
    return -EBADF;
  }
  return socket_copy_address(cell_current_domain_internal(), file, ip, port, addr, addrlen) ? 0 : -EFAULT;
}

int64_t sys_shutdown(uint64_t fd, uint64_t how) {
  int rc = cell_fd_socket_shutdown((int)fd, (int)how);
  return rc < 0 ? (int64_t)rc : 0;
}
