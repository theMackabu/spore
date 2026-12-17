#include "net/route.h"
#include "internal.h"
#include "lib/mem.h"
#include "net/net.h"
#include "net/unix.h"
#include "proc/capabilities.h"
#include "proc/domain.h"
#include "proc/pid_namespace.h"
#include "proc/pipe.h"
#include "proc/user_namespace.h"

struct nl_header {
  uint32_t len;
  uint16_t type, flags;
  uint32_t seq, port;
};
struct address_msg {
  uint8_t family, prefix, flags, scope;
  uint32_t index;
};
struct link_msg {
  uint8_t family, pad;
  uint16_t type;
  int32_t index;
  uint32_t flags, change;
};
struct attr {
  uint16_t len, type;
};
enum { NL_ERROR = 2, NEWLINK = 16, NEWADDR = 20, ADDRESS = 1, LOCAL = 2 };

static struct open_file *bound;
static uint32_t next_port = UINT32_MAX;

static bool bound_port(const struct open_file *file, uint32_t port) {
  for (struct open_file *it = bound; it; it = it->family_next) {
    if (it->net_ns == file->net_ns && it->route_protocol == file->route_protocol && it->route_pid == port) {
      return true;
    }
  }
  return false;
}

int route_bind(struct open_file *file, struct route_address address) {
  if (address.family != ROUTE_FAMILY || address.groups) { return -22; }
  if (file->route_pid) { return !address.port || address.port == file->route_pid ? 0 : -22; }
  uint32_t port = address.port;
  if (port) {
    if (bound_port(file, port)) { return -98; }
  } else {
    port = pidns_self_view(cell_current_pid());
    while (!port || bound_port(file, port)) {
      port = next_port--;
    }
  }
  file->route_pid = port;
  file->family_next = bound;
  bound = file;
  return 0;
}

void route_close(struct open_file *file) {
  if (file->route_pid) {
    struct open_file **link = &bound;
    while (*link != file) {
      link = &(*link)->family_next;
    }
    *link = file->family_next;
  }
  dgram_clear_rx(file);
}

static int loopback_address(const void *payload, size_t len, bool existing, unsigned flags) {
  struct address_msg msg;
  if (len < sizeof(msg)) { return -22; }
  kmemcpy(&msg, payload, sizeof(msg));
  if (msg.index != 1) { return -19; }
  if (msg.family != 2 || msg.prefix != 8 || msg.scope != 254) { return -95; }
  const uint8_t *p = (const uint8_t *)payload + sizeof(msg);
  len -= sizeof(msg);
  bool present = false;
  while (len) {
    struct attr a;
    if (len < sizeof(a)) { return -22; }
    kmemcpy(&a, p, sizeof(a));
    size_t step = ((size_t)a.len + 3) & ~(size_t)3;
    if (a.len < sizeof(a) || step > len) { return -22; }
    if (a.type != ADDRESS && a.type != LOCAL) { return -95; }
    uint32_t ip;
    if (a.len != sizeof(a) + sizeof(ip)) { return -22; }
    kmemcpy(&ip, p + sizeof(a), sizeof(ip));
    if (ip != 0x0100007f) { return -95; }
    present = true;
    p += step;
    len -= step;
  }
  if (!present) { return -22; }
  return existing && (flags & 0x200) ? -17 : 0;
}

enum {
  NL_DONE = 3,
  NL_MULTI = 2,
  NL_DUMP = 0x300,
  GETLINK = 18,
  GETADDR = 22,
  NEWROUTE = 24,
  GETROUTE = 26,
  IFLA_ADDRESS = 1,
  IFLA_IFNAME = 3,
  IFLA_MTU = 4,
  IFLA_OPERSTATE = 16,
  IFA_LABEL = 3,
  RTA_DST = 1,
  RTA_OIF = 4,
  RTA_GATEWAY = 5,
  RTA_PREFSRC = 7,
};

struct route_msg {
  uint8_t family, prefix, source_prefix, tos, table, protocol, scope, type;
  uint32_t flags;
};

struct dump {
  uint8_t data[CELL_DGRAM_RX_CAP];
  size_t used;
  struct nl_header request;
  uint32_t port;
};

static void message(struct dump *d, uint16_t type, const void *body, size_t size) {
  struct nl_header h = {sizeof(h) + size, type, NL_MULTI, d->request.seq, d->port};
  kmemcpy(d->data + d->used, &h, sizeof(h));
  d->used += sizeof(h);
  kmemcpy(d->data + d->used, body, size);
  d->used += size;
}

static void attribute(struct dump *d, size_t start, uint16_t type, const void *value, size_t len) {
  struct attr attr = {sizeof(attr) + len, type};
  kmemcpy(d->data + d->used, &attr, sizeof(attr));
  kmemcpy(d->data + d->used + sizeof(attr), value, len);
  d->used += (attr.len + 3u) & ~3u;
  uint32_t size = d->used - start;
  kmemcpy(d->data + start, &size, sizeof(size));
}

static void dump_link(struct dump *d, bool lo, bool up) {
  size_t start = d->used;
  struct link_msg link = {
    .type = lo ? 772 : 1, .index = lo ? 1 : 2, .flags = (lo ? 8u : 0x1002u) | (up ? 0x10041u : 0)};
  message(d, NEWLINK, &link, sizeof(link));
  uint32_t mtu = lo ? 65536 : 1500;
  uint8_t state = up ? 6 : 2, zero[6] = {0};
  attribute(d, start, IFLA_IFNAME, lo ? "lo" : "eth0", lo ? 3 : 5);
  attribute(d, start, IFLA_MTU, &mtu, sizeof(mtu));
  attribute(d, start, IFLA_ADDRESS, lo ? zero : net_local_mac, 6);
  attribute(d, start, IFLA_OPERSTATE, &state, 1);
}

static void dump_addr(struct dump *d, bool lo, uint32_t ip, uint8_t prefix) {
  size_t start = d->used;
  struct address_msg a = {2, prefix, 0x80, lo ? 254 : 0, lo ? 1u : 2u};
  message(d, NEWADDR, &a, sizeof(a));
  attribute(d, start, ADDRESS, &ip, 4);
  attribute(d, start, LOCAL, &ip, 4);
  attribute(d, start, IFA_LABEL, lo ? "lo" : "eth0", lo ? 3 : 5);
}

static void dump_route(struct dump *d, const struct net_config *cfg, bool gateway, uint8_t prefix) {
  size_t start = d->used;
  struct route_msg r = {.family = 2,
                        .prefix = gateway ? 0 : prefix,
                        .table = 254,
                        .protocol = gateway ? 3 : 2,
                        .scope = gateway ? 0 : 253,
                        .type = 1};
  message(d, NEWROUTE, &r, sizeof(r));
  uint32_t index = 2, network = cfg->local_ip & cfg->netmask;
  attribute(d, start, RTA_OIF, &index, 4);
  if (gateway) {
    attribute(d, start, RTA_GATEWAY, &cfg->gateway_ip, 4);
  } else {
    attribute(d, start, RTA_DST, &network, 4);
    attribute(d, start, RTA_PREFSRC, &cfg->local_ip, 4);
  }
}

static void dump_addr6(struct dump *d, bool lo) {
  size_t start = d->used;
  struct address_msg a = {10, lo ? 128 : 64, 0x80, lo ? 254 : 0, lo ? 1u : 2u};
  uint8_t ip[16];
  net_to_v6(lo ? NET_LOOP6 : NET_LOCAL6, ip);
  message(d, NEWADDR, &a, sizeof(a));
  attribute(d, start, ADDRESS, ip, 16);
}
static void dump_route6(struct dump *d, bool gateway) {
  size_t start = d->used;
  struct route_msg r = {.family = 10,
                        .prefix = gateway ? 0 : 64,
                        .table = 254,
                        .protocol = gateway ? 3 : 2,
                        .scope = gateway ? 0 : 253,
                        .type = 1};
  message(d, NEWROUTE, &r, sizeof(r));
  uint32_t index = 2;
  uint8_t addr[16] = {0xfe, 0xc0, [15] = gateway ? 2 : 0};
  attribute(d, start, RTA_OIF, &index, 4);
  attribute(d, start, gateway ? RTA_GATEWAY : RTA_DST, addr, sizeof(addr));
}

static int route_dump(struct open_file *file, struct nl_header h, uint8_t family) {
  struct dump d = {.request = h, .port = file->route_pid};
  const struct net_namespace *ns = file->net_ns;
  struct net_config cfg;
  net_get_config(&cfg);
  uint8_t prefix = __builtin_popcount(cfg.netmask);
  if (h.type == GETLINK) {
    dump_link(&d, true, !ns || ns->lo_up);
    if (!ns) { dump_link(&d, false, cfg.local_ip != 0); }
  } else if (!family || family == 2) {
    if (h.type == GETADDR) {
      if (!ns || ns->lo_address) { dump_addr(&d, true, net_ipv4(127, 0, 0, 1), 8); }
      if (!ns && cfg.local_ip) { dump_addr(&d, false, cfg.local_ip, prefix); }
    } else if (!ns && cfg.local_ip) {
      if (cfg.gateway_ip) { dump_route(&d, &cfg, true, 0); }
      dump_route(&d, &cfg, false, prefix);
    }
  }
  if (!family || family == 10) {
    if (h.type == GETADDR) {
      if (!ns || ns->lo_address) dump_addr6(&d, true);
      if (!ns) dump_addr6(&d, false);
    } else if (h.type == GETROUTE && !ns) {
      dump_route6(&d, true);
      dump_route6(&d, false);
    }
  }
  int32_t done = 0;
  message(&d, NL_DONE, &done, sizeof(done));
  return dgram_push_rx(file, 0, 0, 0, d.data, d.used) ? 0 : -105;
}

enum {
  SOCK_DIAG_BY_FAMILY = 20,
  AF_UNIX = 1,
  AF_INET = 2,
  AF_INET6 = 10,
  TCP_LISTEN_STATE = 10,
  UNIX_DIAG_NAME = 0,
  UNIX_DIAG_RQLEN = 4,
  UNIX_DIAG_UID = 7
};

struct inet_diag_msg {
  uint8_t family, state, timer, retrans;
  uint16_t sport, dport;
  uint32_t src[4], dst[4], interface, cookie[2];
  uint32_t expires, rx, tx, uid, inode;
};
static_assert(sizeof(struct inet_diag_msg) == 72);

static void diag_inet(struct dump *d, const struct diag_dump *q, const struct open_file *f) {
  if (f->type != OPEN_SOCKET || f->inet6 != (q->family == AF_INET6) || f->socket_proto != q->protocol ||
      (q->protocol != NET_IP_TCP && q->protocol != NET_IP_UDP)) {
    return;
  }
  bool tcp = q->protocol == NET_IP_TCP;
  uint16_t port = tcp ? f->tcp_local_port : f->udp_local_port;
  unsigned state = tcp ? tcp_linux_state(f) : (f->udp_connected ? 1 : 7);
  if (!port || !(q->states & (1u << state)) || (tcp && state == 7)) { return; }
  net_ip_t peer = tcp ? f->tcp_remote_ip : f->udp_remote_ip;
  net_ip_t local = f->bound_ip;
  if (!local && peer) {
    struct net_config cfg;
    net_get_config(&cfg);
    local = net_is_loopback_addr(peer) ? peer : net_is_v6(peer) ? NET_LOCAL6 : cfg.local_ip;
  }
  bool listening = state == TCP_LISTEN_STATE;
  struct inet_diag_msg msg = {.family = q->family,
                              .state = state,
                              .sport = __builtin_bswap16(port),
                              .dport = __builtin_bswap16(tcp ? f->tcp_remote_port : f->udp_remote_port),
                              .src = {local},
                              .dst = {peer},
                              .cookie = {f->file_id, f->file_id >> 32},
                              .rx = listening ? f->tcp_pending_count
                                    : tcp     ? tcp_rx_available(f)
                                              : f->dgram_rx_bytes,
                              .tx = listening ? f->tcp_listen_backlog
                                    : tcp     ? f->tcp_tx_bytes
                                              : 0,
                              .uid = userns_visible(cell_current_domain_internal()->user_ns, false, f->socket_uid),
                              .inode = f->file_id};
  size_t start = d->used;
  if (f->inet6) {
    net_to_v6(local, (uint8_t *)msg.src);
    net_to_v6(peer, (uint8_t *)msg.dst);
  }
  message(d, SOCK_DIAG_BY_FAMILY, &msg, sizeof(msg));
  constexpr int INET_DIAG_INFO = 2;
  if (tcp && (q->show & (1u << (INET_DIAG_INFO - 1)))) {
    struct linux_tcp_info info = tcp_linux_info(f);
    attribute(d, start, INET_DIAG_INFO, &info, sizeof(info));
  }
}

static void diag_unix(struct dump *d, const struct diag_dump *q, const struct open_file *f) {
  bool dgram = f->type == OPEN_SOCKET && f->socket_proto == UNIX_DGRAM_PROTOCOL;
  if (!dgram && f->type == OPEN_SOCKET) { return; }
  bool listening = f->type == OPEN_UNIX_LISTENER;
  unsigned state = listening ? TCP_LISTEN_STATE : (!dgram && f->unix_connected) ? 1 : 7;
  if (!(q->states & (1u << state))) { return; }
  size_t start = d->used;
  struct {
    uint8_t family, type, state, pad;
    uint32_t inode, cookie[2];
  } msg = {AF_UNIX,    dgram ? 2 : cell_pipe_is_packet(f->unix_rx_pipe) ? 5 : 1,
           state,      0,
           f->file_id, {f->file_id, f->file_id >> 32}};
  message(d, SOCK_DIAG_BY_FAMILY, &msg, sizeof(msg));
  if ((q->show & 1) && f->unix_local.len) {
    attribute(d, start, UNIX_DIAG_NAME, f->unix_local.bytes, f->unix_local.len);
  }
  if (q->show & 16) {
    uint32_t queue[2] = {listening ? f->unix_pending_count
                         : dgram   ? f->dgram_rx_bytes
                                   : 0,
                         listening ? f->unix_backlog : 0};
    attribute(d, start, UNIX_DIAG_RQLEN, queue, sizeof(queue));
  }
  if (q->show & 64) {
    uint32_t uid = userns_visible(cell_current_domain_internal()->user_ns, false, f->socket_uid);
    attribute(d, start, UNIX_DIAG_UID, &uid, sizeof(uid));
  }
}

// Socket registration is newest first. Retain a numeric cursor, never a
// pointer into a socket list that may change between receive calls.
int route_diag_next(struct open_file *file) {
  struct diag_dump *q = &file->diag;
  struct dump d = {.request.seq = q->seq, .port = file->route_pid};
  static_assert(FD_PATH_MAX + 96 >= sizeof(struct nl_header) * 2 + sizeof(struct inet_diag_msg) + sizeof(struct attr) +
                                      sizeof(struct linux_tcp_info) + sizeof(int32_t));
  uint64_t before = 0;
  for (const struct open_file *f = socket_first(); f; f = f->proc_next) {
    if (f->net_ns != file->net_ns || f->file_id >= q->before) { continue; }
    if (sizeof(d.data) - d.used < FD_PATH_MAX + 96) {
      before = f->file_id + 1;
      break;
    }
    if (q->family == AF_UNIX) {
      diag_unix(&d, q, f);
    } else if (q->family == AF_INET || q->family == AF_INET6) {
      diag_inet(&d, q, f);
    } else if (q->family == ROUTE_FAMILY && f->type == OPEN_SOCKET && f->socket_proto == ROUTE_PROTOCOL &&
               (q->protocol == 255 || q->protocol == f->route_protocol)) {
      struct {
        uint8_t family, type, protocol, state;
        uint32_t port, dst, group, inode, cookie[2];
      } msg = {ROUTE_FAMILY,
               f->route_type,
               f->route_protocol,
               7,
               f->route_pid,
               0,
               0,
               f->file_id,
               {f->file_id, f->file_id >> 32}};
      message(&d, SOCK_DIAG_BY_FAMILY, &msg, sizeof(msg));
    }
  }
  if (!before) {
    int32_t done = 0;
    message(&d, NL_DONE, &done, sizeof(done));
  }
  if (!dgram_push_rx(file, 0, 0, 0, d.data, d.used)) {
    q->before = 0;
    return -105;
  }
  q->before = before;
  return 0;
}

int64_t route_send(struct open_file *file, const void *data, size_t len) {
  struct nl_header h;
  if (len < sizeof(h)) { return -22; }
  kmemcpy(&h, data, sizeof(h));
  if (h.len != len || !(h.flags & 1)) { return -22; }
  if (!file->route_pid) {
    int rc = route_bind(file, (struct route_address){.family = ROUTE_FAMILY});
    if (rc) { return rc; }
  }
  struct net_namespace *ns = file->net_ns;
  const uint8_t *body = (const uint8_t *)data + sizeof(h);
  size_t size = len - sizeof(h);
  if (file->route_protocol == NETLINK_SOCK_DIAG) {
    if (h.type != SOCK_DIAG_BY_FAMILY || (h.flags & NL_DUMP) != NL_DUMP) { return -95; }
    if (file->dgram_rx_count) { return -16; }
    if (size < 8 || (body[0] == AF_UNIX && size < 24) || ((body[0] == AF_INET || body[0] == AF_INET6) && size < 56)) {
      return -22;
    }
    file->diag = (struct diag_dump){.before = UINT64_MAX, .seq = h.seq, .family = body[0], .protocol = body[1]};
    kmemcpy(&file->diag.states, body + 4, 4);
    if (body[0] == AF_UNIX) { kmemcpy(&file->diag.show, body + 12, 4); }
    if (body[0] == AF_INET || body[0] == AF_INET6) { file->diag.show = body[2]; }
    int result = route_diag_next(file);
    if (result) { return result; }
    cell_socket_wake_file(file);
    return len;
  }
  if ((h.flags & NL_DUMP) == NL_DUMP && (h.type == GETLINK || h.type == GETADDR || h.type == GETROUTE)) {
    if (!size) { return -22; }
    int result = route_dump(file, h, body[0]);
    if (result) { return result; }
    cell_socket_wake_file(file);
    return len;
  }
  int rc = -95;
  bool up = false;
  if (!ns || !cell_ns_capable(ns->owner, CAP_NET_ADMIN)) {
    rc = ns ? -1 : -95;
  } else if (h.type == NEWADDR) {
    rc = loopback_address(body, size, ns->lo_address, h.flags);
  } else if (h.type == NEWLINK && size == sizeof(struct link_msg)) {
    struct link_msg msg;
    kmemcpy(&msg, body, sizeof(msg));
    rc = msg.index != 1 ? -19 : msg.change != 1 ? -95 : 0;
    up = msg.flags & 1;
  }
  if (rc || (h.flags & 4)) {
    struct {
      struct nl_header header;
      int32_t error;
      struct nl_header request;
      struct attr description;
      char text[64];
    } reply = {.header = {0, NL_ERROR, 0x100, h.seq, file->route_pid}, .error = rc, .request = h};
    reply.header.len = sizeof(reply.header) + sizeof(reply.error) + sizeof(h);
    if (rc && file->route_ext_ack) {
      const char *reason = rc == -1    ? "Network administration permission required"
                           : rc == -19 ? "Unknown interface"
                           : rc == -95 ? "Unsupported routing operation"
                                       : "Invalid interface address request";
      size_t bytes = kstrlen(reason) + 1;
      reply.description = (struct attr){sizeof(struct attr) + bytes, 1}; // NLMSGERR_ATTR_MSG
      kmemcpy(reply.text, reason, bytes);
      reply.header.flags |= 0x200; // NLM_F_ACK_TLVS
      reply.header.len += (reply.description.len + 3u) & ~3u;
    }
    if (!dgram_push_rx(file, 0, 0, 0, &reply, reply.header.len)) { return -105; }
  }
  if (!rc) {
    if (h.type == NEWLINK) {
      ns->lo_up = up;
    } else {
      ns->lo_address = true;
    }
  }
  cell_socket_wake_file(file);
  return len;
}
