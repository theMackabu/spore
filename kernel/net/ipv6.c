#include "ipv6.h"
#include "drivers/virtio_net.h"
#include "lib/mem.h"
#include "net/link.h"
#include "net/net.h"
#include "net/socket.h"
#include "proc/accounting.h"

// The QEMU user network supplies fec0::/64 and a router at fec0::2.
// Discover the next hop's Ethernet address before sending queued data.
enum { ICMP6 = 58, ETH = 14, HEADER = 40, MTU = 1500, NEIGHBORS = 16, PENDING = 16 };
static const uint8_t router[16] = {0xfe, 0xc0, [15] = 2};
static struct neighbor {
  uint8_t addr[16], mac[6];
  uint64_t expires;
} neighbors[NEIGHBORS];
static struct pending {
  uint8_t target[16], frame[ETH + MTU];
  unsigned len, retries;
  uint64_t retry;
} pending[PENDING];
static unsigned next_neighbor, queued;
static uint16_t be16(const uint8_t *p) {
  return (p[0] << 8) | p[1];
}
static uint32_t be32(const uint8_t *p) {
  return ((uint32_t)be16(p) << 16) | be16(p + 2);
}
static void put16(uint8_t *p, uint16_t value) {
  p[0] = value >> 8;
  p[1] = value;
}
static uint16_t checksum(const uint8_t *ip) {
  unsigned n = be16(ip + 4), sum = n + ip[6];
  for (unsigned i = 8; i < HEADER; i += 2)
    sum += be16(ip + i);
  for (unsigned i = 0; i + 1 < n; i += 2)
    sum += be16(ip + HEADER + i);
  if (n & 1) sum += ip[HEADER + n - 1] << 8;
  while (sum >> 16)
    sum = (sum >> 16) + (sum & 65535);
  return (uint16_t)~sum;
}
static uint8_t *init_frame(uint8_t *frame, const uint8_t *dst, uint8_t protocol, uint8_t hops, uint8_t tos,
                           unsigned n) {
  kmemcpy(frame + 6, net_local_mac, 6);
  put16(frame + 12, 0x86dd);
  uint8_t *ip = frame + ETH;
  ip[0] = 0x60 | (tos >> 4);
  ip[1] = tos << 4;
  ip[2] = ip[3] = 0;
  put16(ip + 4, n);
  ip[6] = protocol;
  ip[7] = hops;
  net_to_v6(NET_LOCAL6, ip + 8);
  kmemcpy(ip + 24, dst, 16);
  return ip + HEADER;
}
static void discovery(const uint8_t *target, const uint8_t *dest, const uint8_t *mac) {
  uint8_t frame[ETH + HEADER + 32] = {0};
  uint8_t group[16] = {0xff, 2, [11] = 1, 0xff, target[13], target[14], target[15]};
  uint8_t multicast[6] = {0x33, 0x33, 0xff, target[13], target[14], target[15]};
  kmemcpy(frame, mac ? mac : multicast, 6);
  uint8_t *m = init_frame(frame, dest ? dest : group, ICMP6, 255, 0, 32);
  m[0] = dest ? 136 : 135;
  if (dest) m[4] = 0x60;
  kmemcpy(m + 8, target, 16);
  m[24] = dest ? 2 : 1;
  m[25] = 1;
  kmemcpy(m + 26, net_local_mac, 6);
  put16(m + 2, checksum(frame + ETH));
  net_send_ethernet(frame, sizeof(frame));
}
static void learn(const uint8_t *address, const uint8_t *mac) {
  if (mac[0] & 1) return;
  struct neighbor *entry = NULL;
  for (unsigned i = 0; i < NEIGHBORS; i++)
    if (!kmemcmp(neighbors[i].addr, address, 16)) {
      entry = &neighbors[i];
      break;
    }
  if (!entry) entry = &neighbors[next_neighbor++ % NEIGHBORS];
  kmemcpy(entry->addr, address, 16);
  kmemcpy(entry->mac, mac, 6);
  entry->expires = cell_uptime_ticks() + 3000;
  for (unsigned i = 0; i < PENDING; i++) {
    struct pending *p = &pending[i];
    if (!p->len || kmemcmp(p->target, address, 16)) continue;
    kmemcpy(p->frame, mac, 6);
    unsigned len = p->len;
    p->len = 0;
    queued--;
    net_send_ethernet(p->frame, len);
  }
}
void ipv6_init(void) {
  kmemset(neighbors, 0, sizeof(neighbors));
  kmemset(pending, 0, sizeof(pending));
  queued = next_neighbor = 0;
}
void ipv6_poll(void) {
  if (!queued) return;
  uint64_t now = cell_uptime_ticks();
  for (unsigned i = 0; i < PENDING; i++) {
    struct pending *p = &pending[i];
    if (!p->len || now < p->retry) continue;
    if (p->retries++ >= 3) {
      p->len = 0;
      queued--;
      continue;
    }
    p->retry = now + 100;
    discovery(p->target, NULL, NULL);
  }
}
bool ipv6_send(net_ip_t dst, uint8_t proto, uint8_t ttl, uint8_t tos, const uint8_t *payload, size_t len) {
  if (len > MTU - HEADER || len < 8 || (proto == NET_IP_TCP && len < 20)) return false;
  uint8_t dest[16], frame[ETH + MTU];
  net_to_v6(dst, dest);
  if (dest[0] == 0xff) return false;
  uint8_t *m = init_frame(frame, dest, proto, ttl ? ttl : 64, tos, len);
  kmemcpy(m, payload, len);
  unsigned offset = proto == NET_IP_TCP ? 16 : proto == NET_IP_UDP ? 6 : 2;
  put16(m + offset, 0);
  uint16_t sum = checksum(frame + ETH);
  put16(m + offset, !sum && proto == NET_IP_UDP ? 0xffff : sum);
  unsigned total = ETH + HEADER + len;
  if (dst == NET_LOCAL6) {
    kmemcpy(frame, net_local_mac, 6);
    ipv6_receive(frame, total);
    return true;
  }
  const uint8_t *target = !kmemcmp(dest, router, 8) ? dest : router;
  uint64_t now = cell_uptime_ticks();
  for (unsigned i = 0; i < NEIGHBORS; i++) {
    struct neighbor *n = &neighbors[i];
    if (n->expires > now && !kmemcmp(n->addr, target, 16)) {
      kmemcpy(frame, n->mac, 6);
      return net_send_ethernet(frame, total);
    }
  }
  struct pending *free = NULL;
  bool waiting = false;
  for (unsigned i = 0; i < PENDING; i++) {
    if (!pending[i].len) {
      if (!free) free = &pending[i];
    } else if (!kmemcmp(pending[i].target, target, 16)) waiting = true;
  }
  if (!free) return false;
  kmemcpy(free->target, target, 16);
  kmemcpy(free->frame + 6, frame + 6, total - 6);
  free->len = total;
  free->retry = now + 100;
  free->retries = 0;
  queued++;
  if (!waiting) discovery(target, NULL, NULL);
  return true;
}

static void icmp(const uint8_t *frame, unsigned n, net_ip_t src, net_ip_t dst) {
  const uint8_t *ip = frame + ETH, *m = ip + HEADER;
  if (n < 8 || m[1]) return;
  if (m[0] == 128 && dst == NET_LOCAL6) {
    uint8_t reply[MTU - HEADER];
    kmemcpy(reply, m, n);
    reply[0] = 129;
    ipv6_send(src, ICMP6, 64, 0, reply, n);
    return;
  }
  if (ip[7] != 255 || n < 24) return;
  net_ip_t target = net_from_v6(m + 8);
  if (m[0] == 135 && target == NET_LOCAL6) {
    uint8_t local[16];
    net_to_v6(NET_LOCAL6, local);
    uint8_t group[16] = {0xff, 2, [11] = 1, 0xff, [15] = 0x15};
    if (dst != NET_LOCAL6 && kmemcmp(ip + 24, group, 16)) return;
    discovery(local, ip + 8, frame + 6);
  } else if (m[0] == 136 && dst == NET_LOCAL6 && target == src && (m[4] & 0x40)) {
    for (unsigned i = 0; i < PENDING; i++)
      if (pending[i].len && !kmemcmp(pending[i].target, m + 8, 16)) {
        learn(m + 8, frame + 6);
        break;
      }
  }
}

void ipv6_receive(const uint8_t *frame, size_t len) {
  if (len < ETH + HEADER || (frame[6] & 1)) return;
  const uint8_t *ip = frame + ETH, *m = ip + HEADER;
  unsigned n = be16(ip + 4);
  if ((ip[0] >> 4) != 6 || !ip[7] || n > MTU - HEADER || len < ETH + HEADER + n) return;
  net_ip_t src = net_from_v6(ip + 8), dst = net_from_v6(ip + 24);
  if (!net_is_v6(src) || src == NET_LOOP6 || ip[8] == 0xff) return;
  if (dst == NET_LOCAL6) {
    if (kmemcmp(frame, net_local_mac, 6)) return;
  } else if (ip[6] != ICMP6 || ip[24] != 0xff || frame[0] != 0x33 || frame[1] != 0x33) return;
  if (checksum(ip)) return;
  if (ip[6] == ICMP6) {
    icmp(frame, n, src, dst);
    return;
  }
  if (n < 8 || !be16(m + 2)) return;
  if (ip[6] == NET_IP_UDP && be16(m + 4) == n && be16(m + 6)) {
    cell_net_deliver_udp(NULL, src, ip[7], be16(m), be16(m + 2), m + 8, n - 8);
  } else if (ip[6] == NET_IP_TCP && n >= 20 && be16(m)) {
    unsigned header = (m[12] >> 4) * 4;
    if (header < 20 || header > n || ((m[13] & 2) && (m[13] & 5))) return;
    cell_net_deliver_tcp(NULL, src, be16(m), be16(m + 2), be32(m + 4), be32(m + 8), be16(m + 14), m[13], m + 20,
                         header - 20, m + header, n - header);
  }
}
