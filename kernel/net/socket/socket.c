#include "abi/linux/shared/socket_options.h"
#include "internal.h"

#include "net/net.h"
#include "net/route.h"
#include "net/unix.h"
#include "proc/accounting.h"
#include "proc/domain.h"
#include "proc/epoll.h"
#include "proc/memory.h"
#include "proc/pipe.h"
#include "proc/poll.h"
#include "proc/thread.h"

enum {
  SOL_SOCKET = 1,
  SOCK_STREAM = 1,
  SOCK_DGRAM = 2,
  ENOPROTOOPT = 92,
  DEFAULT_SOCKET_BUFFER = 262144,
  TCP_SEND_BUFFER_CAP = CELL_TCP_TX_CAP * CELL_TCP_TX_QUEUE_CAP,
  DGRAM_RECEIVE_BUFFER_CAP = CELL_DGRAM_RX_CAP * CELL_DGRAM_RX_QUEUE_CAP,
};

uint16_t net_bswap16(uint16_t v) {
  return (uint16_t)((v << 8) | (v >> 8));
}

static uint32_t socket_buffer_cap(const struct open_file *file, bool receive) {
  if (file == NULL) { return DEFAULT_SOCKET_BUFFER; }
  if (file->type == OPEN_SOCKET && file->socket_proto == IPPROTO_TCP) {
    return receive ? CELL_TCP_RX_CAP : TCP_SEND_BUFFER_CAP;
  }
  if (file->type == OPEN_SOCKET && (file->socket_proto == IPPROTO_UDP || file->socket_proto == IPPROTO_ICMP)) {
    return receive ? DGRAM_RECEIVE_BUFFER_CAP : DEFAULT_SOCKET_BUFFER;
  }
  return DEFAULT_SOCKET_BUFFER;
}

uint32_t socket_effective_buffer(const struct open_file *file, bool receive) {
  if (file == NULL) { return DEFAULT_SOCKET_BUFFER; }
  uint32_t configured = receive ? file->so_rcvbuf : file->so_sndbuf;
  uint32_t cap = socket_buffer_cap(file, receive);
  if (configured == 0) { return cap; }
  return configured > cap ? cap : configured;
}

uint32_t socket_effective_rcvlowat(const struct open_file *file) {
  return file == NULL || file->so_rcvlowat == 0 ? 1 : file->so_rcvlowat;
}

uint8_t socket_effective_ttl(const struct open_file *file) {
  return file == NULL || file->ip_ttl == 0 ? 64 : (uint8_t)file->ip_ttl;
}

int cell_socket_poll_events(const struct open_file *file, int events) {
  switch (file->type) {
  case OPEN_SOCKET:
    return file->socket_proto == IPPROTO_TCP ? tcp_poll_events(file, events) : dgram_poll_events(file, events);
  case OPEN_UNIX_LISTENER:
  case OPEN_UNIX_STREAM:
    return unix_poll_events(file, events);
  default:
    return CELL_POLLNVAL;
  }
}

static struct open_file *sockets;

struct open_file *socket_first(void) {
  return sockets;
}

void socket_register(struct open_file *file, uint32_t uid) {
  file->socket_uid = uid;
  file->proc_link = &sockets;
  file->proc_next = sockets;
  if (sockets) { sockets->proc_link = &file->proc_next; }
  sockets = file;
}

void socket_unregister(struct open_file *file) {
  *file->proc_link = file->proc_next;
  if (file->proc_next) { file->proc_next->proc_link = file->proc_link; }
}

unsigned tcp_linux_state(const struct open_file *file) {
  switch (file->tcp_state) {
  case TCP_ESTABLISHED:
    return file->tcp_fin ? 8 : 1;
  case TCP_SYN_SENT:
    return 2;
  case TCP_SYN_RECEIVED:
    return 3;
  case TCP_FIN_WAIT:
    return 4;
  case TCP_LISTEN:
    return 10;
  default:
    return 7;
  }
}

struct linux_tcp_info tcp_linux_info(const struct open_file *file) {
  unsigned mss_cap = net_is_v6(file->tcp_remote_ip) ? 1440 : CELL_TCP_TX_CAP;
  unsigned mss = file->tcp_remote_mss;
  if (!mss || mss > mss_cap) { mss = mss_cap; }
  uint32_t used = tcp_rx_available(file), cap = socket_effective_buffer(file, true);
  uint8_t scales = (file->tcp_remote_window_scale & 15) | (file->tcp_local_window_scale << 4);
  return (struct linux_tcp_info){.state = tcp_linux_state(file),
                                 .retransmits = file->tcp_syn_retries,
                                 .probes = file->tcp_keepalive_probes,
                                 .scales = scales,
                                 .options = scales ? 4 : 0,
                                 .rto = file->tcp_rto_ticks * 10000,
                                 .snd_mss = mss,
                                 .rcv_mss = mss_cap,
                                 .advmss = mss_cap,
                                 .unacked =
                                   file->tcp_state == TCP_LISTEN ? file->tcp_pending_count : file->tcp_tx_count,
                                 .sacked = file->tcp_state == TCP_LISTEN ? file->tcp_listen_backlog : 0,
                                 .rtt = file->tcp_srtt_ticks_x8 * 1250,
                                 .rttvar = file->tcp_rttvar_ticks_x4 * 2500,
                                 .rcv_space = cap > used ? cap - used : 0};
}

static struct open_file *alloc_socket(uint8_t proto) {
  struct open_file *file = cell_alloc_open_file();
  if (!file) { return NULL; }
  file->type = OPEN_SOCKET;
  socket_register(file, cell_current_fsuid());
  file->net_ns = netns_retain(cell_current_domain_internal()->net_ns);
  file->socket_proto = proto;
  if (proto == IPPROTO_TCP) { tcp_init_socket(file); }
  if (proto == UNIX_DGRAM_PROTOCOL && unix_dgram_init(file)) {
    cell_release_open_file(file);
    return NULL;
  }
  return file;
}

int cell_fd_socket_create(uint8_t proto) {
  struct open_file *file = alloc_socket(proto);
  return file ? cell_install_fd(cell_current_domain_internal(), file, false) : -12;
}

int cell_fd_unix_dgram_pair(int flags, uint64_t sv) {
  struct open_file *a = alloc_socket(UNIX_DGRAM_PROTOCOL), *b = alloc_socket(UNIX_DGRAM_PROTOCOL);
  if (!a || !b) {
    cell_release_open_file(a);
    cell_release_open_file(b);
    return -12;
  }
  a->unix_dgram_peer = b->unix_dgram_id;
  b->unix_dgram_peer = a->unix_dgram_id;
  a->flags = b->flags = flags & CELL_O_NONBLOCK;
  return cell_install_fd_pair(cell_current_domain_internal(), a, b, flags & CELL_O_CLOEXEC, sv);
}

bool cell_fd_socket_info(int fd, int32_t *type, int32_t *proto) {
  struct domain *domain = cell_current_domain_internal();
  struct open_file *file = cell_file_at(domain, fd);
  if (file == NULL) { return false; }
  if (file->type == OPEN_UNIX_STREAM || file->type == OPEN_UNIX_LISTENER) {
    if (type != NULL) { *type = cell_pipe_is_packet(file->unix_rx_pipe) ? 5 : SOCK_STREAM; }
    if (proto != NULL) { *proto = 0; }
    return true;
  }
  if (file->type != OPEN_SOCKET) { return false; }
  if (file->socket_proto == PACKET_PROTOCOL) {
    if (type) *type = file->packet_type;
    if (proto) *proto = file->packet_address.protocol;
    return true;
  }
  if (type != NULL) {
    *type = file->socket_proto == ROUTE_PROTOCOL ? file->route_type
            : file->socket_proto == IPPROTO_TCP  ? SOCK_STREAM
                                                 : SOCK_DGRAM;
  }
  if (proto != NULL) {
    *proto = file->socket_proto == ROUTE_PROTOCOL        ? file->route_protocol
             : file->socket_proto == UNIX_DGRAM_PROTOCOL ? 0
                                                         : file->socket_proto;
  }
  return true;
}

int cell_fd_socket_error(int fd, bool clear) {
  struct domain *domain = cell_current_domain_internal();
  struct open_file *file = cell_file_at(domain, fd);
  if (file == NULL) { return -9; }
  if (file->type == OPEN_SOCKET && file->socket_proto == IPPROTO_TCP) {
    int err = file->tcp_error;
    if (clear && err) {
      file->tcp_error = 0;
      cell_epoll_file_changed(file);
    }
    return err;
  }
  if (file->type == OPEN_SOCKET && file->socket_proto == IPPROTO_UDP) {
    int err = file->udp_error;
    if (clear && err) {
      file->udp_error = 0;
      cell_epoll_file_changed(file);
    }
    return err;
  }
  if (file->type == OPEN_SOCKET || file->type == OPEN_UNIX_STREAM || file->type == OPEN_UNIX_LISTENER) { return 0; }
  return -9;
}

int cell_fd_socket_get_int_option(int fd, int level, int optname, int32_t *out) {
  struct domain *domain = cell_current_domain_internal();
  struct open_file *file = cell_file_at(domain, fd);
  if (out == NULL || file == NULL) { return -9; }
  if (file->type != OPEN_SOCKET && file->type != OPEN_UNIX_STREAM && file->type != OPEN_UNIX_LISTENER) { return -9; }
  if (level == SOL_SOCKET) {
    switch (optname) {
    case SO_REUSEADDR:
      *out = file->so_reuseaddr ? 1 : 0;
      return 0;
    case SO_REUSEPORT:
      *out = file->so_reuseport ? 1 : 0;
      return 0;
    case SO_DONTROUTE:
      *out = file->so_dontroute ? 1 : 0;
      return 0;
    case SO_BROADCAST:
      *out = file->so_broadcast ? 1 : 0;
      return 0;
    case SO_KEEPALIVE:
      *out = file->so_keepalive ? 1 : 0;
      return 0;
    case SO_RCVLOWAT:
      *out = (int32_t)socket_effective_rcvlowat(file);
      return 0;
    case SO_SNDLOWAT:
      *out = 1;
      return 0;
    case SO_SNDBUF:
      *out = (int32_t)socket_effective_buffer(file, false);
      return 0;
    case SO_RCVBUF:
      *out = (int32_t)socket_effective_buffer(file, true);
      return 0;
    default:
      return -ENOPROTOOPT;
    }
  }
  if (level == IPPROTO_TCP) {
    if (file->type != OPEN_SOCKET || file->socket_proto != IPPROTO_TCP) { return -ENOPROTOOPT; }
    switch (optname) {
    case TCP_NODELAY:
      *out = file->tcp_nodelay ? 1 : 0;
      return 0;
    case TCP_KEEPIDLE:
      *out = (int32_t)file->tcp_keepidle;
      return 0;
    case TCP_KEEPINTVL:
      *out = (int32_t)file->tcp_keepintvl;
      return 0;
    case TCP_KEEPCNT:
      *out = (int32_t)file->tcp_keepcnt;
      return 0;
    case TCP_USER_TIMEOUT:
      *out = (int32_t)file->tcp_user_timeout_ms;
      return 0;
    default:
      return -ENOPROTOOPT;
    }
  }
  if (level == IPPROTO_IP) {
    if (file->type != OPEN_SOCKET) { return -ENOPROTOOPT; }
    switch (optname) {
    case IP_TOS:
      *out = (int32_t)file->ip_tos;
      return 0;
    case IP_RECVTTL:
      *out = file->ip_recvttl;
      return 0;
    case IP_TTL:
      *out = (int32_t)socket_effective_ttl(file);
      return 0;
    case IP_MTU_DISCOVER:
      *out = (int32_t)file->ip_mtu_discover;
      return 0;
    case IP_BIND_ADDRESS_NO_PORT:
      *out = file->ip_bind_address_no_port ? 1 : 0;
      return 0;
    default:
      return -ENOPROTOOPT;
    }
  }
  return -ENOPROTOOPT;
}

bool cell_fd_socket_get_linger(int fd, bool *enabled, uint32_t *seconds) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL || enabled == NULL || seconds == NULL || cell_file_at(domain, fd) == NULL) { return false; }
  struct open_file *file = cell_file_at(domain, fd);
  if (file->type != OPEN_SOCKET && file->type != OPEN_UNIX_STREAM && file->type != OPEN_UNIX_LISTENER) { return false; }
  *enabled = file->so_linger_enabled;
  *seconds = file->so_linger_seconds;
  return true;
}

int cell_fd_socket_set_int_option(int fd, int level, int optname, int32_t value) {
  struct domain *domain = cell_current_domain_internal();
  struct open_file *file = cell_file_at(domain, fd);
  if (file == NULL) { return -9; }
  if (file->type != OPEN_SOCKET && file->type != OPEN_UNIX_STREAM && file->type != OPEN_UNIX_LISTENER) { return -9; }
  if (level == SOL_SOCKET) {
    switch (optname) {
    case SO_REUSEADDR:
      file->so_reuseaddr = value != 0;
      return 0;
    case SO_REUSEPORT:
      file->so_reuseport = value != 0;
      return 0;
    case SO_DONTROUTE:
      file->so_dontroute = value != 0;
      return 0;
    case SO_BROADCAST:
      file->so_broadcast = value != 0;
      return 0;
    case SO_KEEPALIVE:
      file->so_keepalive = value != 0;
      return 0;
    case SO_SNDBUF:
      if (value <= 0) { return -EINVAL; }
      file->so_sndbuf =
        (uint32_t)value > socket_buffer_cap(file, false) ? socket_buffer_cap(file, false) : (uint32_t)value;
      cell_socket_wake_file(file);
      return 0;
    case SO_RCVBUF:
      if (value <= 0) { return -EINVAL; }
      file->so_rcvbuf =
        (uint32_t)value > socket_buffer_cap(file, true) ? socket_buffer_cap(file, true) : (uint32_t)value;
      return 0;
    case SO_RCVLOWAT:
      if (value <= 0) { return -EINVAL; }
      file->so_rcvlowat = (uint32_t)value;
      cell_socket_wake_file(file);
      return 0;
    default:
      return -ENOPROTOOPT;
    }
  }
  if (level == IPPROTO_TCP) {
    if (file->type != OPEN_SOCKET || file->socket_proto != IPPROTO_TCP) { return -ENOPROTOOPT; }
    switch (optname) {
    case TCP_NODELAY:
      file->tcp_nodelay = value != 0;
      return 0;
    case TCP_KEEPIDLE:
      if (value <= 0) { return -EINVAL; }
      file->tcp_keepidle = (uint32_t)value;
      return 0;
    case TCP_KEEPINTVL:
      if (value <= 0) { return -EINVAL; }
      file->tcp_keepintvl = (uint32_t)value;
      return 0;
    case TCP_KEEPCNT:
      if (value <= 0 || value > UINT8_MAX) { return -EINVAL; }
      file->tcp_keepcnt = (uint32_t)value;
      return 0;
    case TCP_USER_TIMEOUT:
      if (value < 0) { return -EINVAL; }
      file->tcp_user_timeout_ms = (uint32_t)value;
      return 0;
    case TCP_FASTOPEN:
    case TCP_FASTOPEN_CONNECT:
      return 0;
    default:
      return -ENOPROTOOPT;
    }
  }
  if (level == IPPROTO_IP) {
    if (file->type != OPEN_SOCKET) { return -ENOPROTOOPT; }
    switch (optname) {
    case IP_TOS:
      if (value < 0 || value > 255) { return -EINVAL; }
      file->ip_tos = (uint32_t)value;
      return 0;
    case IP_RECVTTL:
      file->ip_recvttl = value != 0;
      return 0;
    case IP_TTL:
      if (value <= 0 || value > 255) { return -EINVAL; }
      file->ip_ttl = (uint32_t)value;
      return 0;
    case IP_MTU_DISCOVER:
      file->ip_mtu_discover = (uint32_t)value;
      return 0;
    case IP_BIND_ADDRESS_NO_PORT:
      file->ip_bind_address_no_port = value != 0;
      return 0;
    default:
      return -ENOPROTOOPT;
    }
  }
  return -ENOPROTOOPT;
}

bool cell_fd_socket_set_linger(int fd, bool enabled, uint32_t seconds) {
  struct domain *domain = cell_current_domain_internal();
  struct open_file *file = cell_file_at(domain, fd);
  if (file == NULL) { return false; }
  if (file->type != OPEN_SOCKET && file->type != OPEN_UNIX_STREAM && file->type != OPEN_UNIX_LISTENER) { return false; }
  file->so_linger_enabled = enabled;
  file->so_linger_seconds = seconds;
  return true;
}

bool cell_fd_socket_accepting(int fd, bool *accepting) {
  struct domain *domain = cell_current_domain_internal();
  struct open_file *file = cell_file_at(domain, fd);
  if (domain == NULL || accepting == NULL || file == NULL) { return false; }
  *accepting = (file->type == OPEN_SOCKET && file->socket_proto == IPPROTO_TCP && file->tcp_state == TCP_LISTEN) ||
               file->type == OPEN_UNIX_LISTENER;
  return file->type == OPEN_SOCKET || file->type == OPEN_UNIX_STREAM || file->type == OPEN_UNIX_LISTENER;
}

bool cell_fd_socket_get_timeout(int fd, bool receive, uint64_t *ticks) {
  struct domain *domain = cell_current_domain_internal();
  struct open_file *file = cell_file_at(domain, fd);
  if (domain == NULL || ticks == NULL || file == NULL) { return false; }
  if (file->type != OPEN_SOCKET && file->type != OPEN_UNIX_STREAM && file->type != OPEN_UNIX_LISTENER) { return false; }
  *ticks = receive ? file->so_rcvtimeo_ticks : file->so_sndtimeo_ticks;
  return true;
}

bool cell_fd_socket_set_timeout(int fd, bool receive, uint64_t ticks) {
  struct domain *domain = cell_current_domain_internal();
  struct open_file *file = cell_file_at(domain, fd);
  if (file == NULL) { return false; }
  if (file->type != OPEN_SOCKET && file->type != OPEN_UNIX_STREAM && file->type != OPEN_UNIX_LISTENER) { return false; }
  if (receive) {
    file->so_rcvtimeo_ticks = ticks;
  } else {
    file->so_sndtimeo_ticks = ticks;
  }
  return true;
}

bool cell_fd_socket_local_addr(int fd, net_ip_t *ip, uint16_t *port) {
  struct domain *domain = cell_current_domain_internal();
  struct open_file *file = cell_file_at(domain, fd);
  if (file == NULL) { return false; }
  if (file->type != OPEN_SOCKET) { return false; }
  struct net_config cfg;
  net_get_config(&cfg);
  if (ip) {
    net_ip_t peer = file->socket_proto == IPPROTO_TCP ? file->tcp_remote_ip : file->udp_remote_ip;
    *ip = file->bound_ip       ? file->bound_ip
          : !peer              ? 0
          : net_loopback(peer) ? peer
          : net_is_v6(peer)    ? NET_LOCAL6
                               : cfg.local_ip;
  }
  if (port != NULL) {
    if (file->socket_proto == IPPROTO_TCP) {
      *port = file->tcp_local_port;
    } else {
      *port = file->udp_local_port;
    }
  }
  return true;
}

bool cell_fd_socket_peer_addr(int fd, net_ip_t *ip, uint16_t *port) {
  struct domain *domain = cell_current_domain_internal();
  struct open_file *file = cell_file_at(domain, fd);
  if (file == NULL) { return false; }
  if (file->type != OPEN_SOCKET) { return false; }
  if (file->socket_proto == IPPROTO_TCP) {
    if (file->tcp_state != TCP_ESTABLISHED && file->tcp_state != TCP_FIN_WAIT) { return false; }
    if (ip != NULL) { *ip = file->tcp_remote_ip; }
    if (port != NULL) { *port = file->tcp_remote_port; }
    return true;
  }
  if (file->socket_proto == IPPROTO_UDP && file->udp_connected) {
    if (ip != NULL) { *ip = file->udp_remote_ip; }
    if (port != NULL) { *port = file->udp_remote_port; }
    return true;
  }
  return false;
}

void cell_socket_release_file(struct open_file *file) {
  if (file == NULL || file->type != OPEN_SOCKET) { return; }
  if (file->socket_proto == IPPROTO_TCP) { tcp_release_file(file); }
  if (file->socket_proto == IPPROTO_UDP || file->socket_proto == IPPROTO_ICMP) { udp_release_file(file); }
  if (file->socket_proto == PACKET_PROTOCOL) packet_close(file);
  if (file->socket_proto == ROUTE_PROTOCOL) { route_close(file); }
  if (file->socket_proto == UNIX_DGRAM_PROTOCOL) { unix_dgram_close(file); }
  netns_release(file->net_ns);
}

int64_t cell_fd_socket_recv(int fd, uint64_t buf, uint64_t len, uint32_t flags, bool dontwait, struct trap_frame *frame,
                            uint64_t addr, uint64_t addrlen) {
  struct domain *domain = cell_current_domain_internal();
  struct open_file *file = cell_file_at(domain, fd);
  if (file == NULL) { return -9; }
  if (file->type == OPEN_UNIX_STREAM) {
    if (!file->unix_connected) { return -ENOTCONN; }
    int64_t got = cell_pipe_recv_user(domain, file->unix_rx_pipe, buf, len, flags);
    if (got != -EAGAIN || dontwait || (file->flags & CELL_O_NONBLOCK) != 0 || frame == NULL) { return got; }
    return cell_block_current(
      frame, (struct thread_wait){.reason = WAIT_PIPE, .target = fd, .buf = buf, .len = len, .socket_flags = flags});
  }
  if (file->type != OPEN_SOCKET) { return -9; }
  net_poll();
  bool can_block = !dontwait && (file->flags & CELL_O_NONBLOCK) == 0 && frame != NULL;
  if (file->socket_proto == IPPROTO_TCP) {
    if (can_block && tcp_recv_waitall_pending(file, len, flags)) {
      return cell_block_current_on_socket_flags_timeout(fd, buf, len, 0, 0, flags, file->so_rcvtimeo_ticks, frame);
    }
    int64_t got = cell_socket_tcp_read_to_domain_flags(domain, file, buf, len, flags);
    if (got != -EAGAIN || !can_block) { return got; }
    return cell_block_current_on_socket_flags_timeout(fd, buf, len, 0, 0, flags, file->so_rcvtimeo_ticks, frame);
  }
  if (file->socket_proto == IPPROTO_UDP && file->udp_error != 0) {
    int err = file->udp_error;
    file->udp_error = 0;
    cell_epoll_file_changed(file);
    return -(int64_t)err;
  }
  if (file->dgram_rx_count == 0) {
    if (dontwait || (file->flags & CELL_O_NONBLOCK) != 0) { return -EAGAIN; }
    if (frame == NULL) { return -EAGAIN; }
    return cell_block_current_on_socket_flags_timeout(fd, buf, len, addr, addrlen, flags, file->so_rcvtimeo_ticks,
                                                      frame);
  }
  return dgram_read_to_domain(domain, file, buf, len, addr, addrlen, flags);
}

bool cell_fd_is_datagram(int fd) {
  int32_t type;
  return cell_fd_socket_info(fd, &type, NULL) && type == SOCK_DGRAM;
}

bool socket_copy_address(struct domain *domain, const struct open_file *file, net_ip_t ip, uint16_t port, uint64_t addr,
                         uint64_t addrlen) {
  struct user_address_space *as = cell_domain_as(domain);
  uint32_t size;
  if (!addrlen || !vmm_copy_from_user(as, &size, addrlen, 4)) return false;
  struct {
    uint16_t family, port;
    uint32_t v4;
    uint8_t v6[16];
    uint32_t scope;
  } sa = {.family = file->inet6 ? 10 : 2, .port = __builtin_bswap16(port)};
  if (file->inet6) net_to_v6(ip, sa.v6);
  else sa.v4 = ip;
  uint32_t actual = file->inet6 ? 28 : 16;
  if (size > actual) size = actual;
  return (!size || vmm_copy_to_user(as, addr, &sa, size)) && vmm_copy_to_user(as, addrlen, &actual, 4);
}
