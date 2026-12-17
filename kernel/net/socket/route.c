#include "net/route.h"
#include "internal.h"
#include "lib/mem.h"
#include "net/net.h"
#include "proc/capabilities.h"
#include "proc/domain.h"
#include "proc/pid_namespace.h"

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

static bool bound_port(const struct net_namespace *ns, uint32_t port) {
  for (struct open_file *it = bound; it; it = it->family_next) {
    if (it->net_ns == ns && it->route_pid == port) { return true; }
  }
  return false;
}

int route_bind(struct open_file *file, struct route_address address) {
  if (address.family != ROUTE_FAMILY || address.groups) { return -22; }
  if (file->route_pid) { return !address.port || address.port == file->route_pid ? 0 : -22; }
  uint32_t port = address.port;
  if (port) {
    if (bound_port(file->net_ns, port)) { return -98; }
  } else {
    port = pidns_self_view(cell_current_pid());
    while (!port || bound_port(file->net_ns, port)) {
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
  uint8_t data[512];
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

static int route_dump(struct open_file *file, struct nl_header h, uint8_t family) {
  // At most two 68-byte links, two addresses or two routes, followed by NLMSG_DONE.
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
  int32_t done = 0;
  message(&d, NL_DONE, &done, sizeof(done));
  return dgram_push_rx(file, 0, 0, 0, d.data, d.used) ? 0 : -105;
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
    } reply = {{sizeof(reply), NL_ERROR, 0x100, h.seq, file->route_pid}, rc, h};
    if (!dgram_push_rx(file, 0, 0, 0, &reply, sizeof(reply))) { return -105; }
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
