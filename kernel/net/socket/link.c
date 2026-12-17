#include "drivers/virtio_net.h"
#include "internal.h"
#include "lib/mem.h"
#include "net/net.h"
#include "proc/capabilities.h"
#include "proc/domain.h"
#include "proc/policy.h"

enum { DGRAM = 2, RAW = 3, LO = 1, ETH = 2, ETH_ALL = 3 };
static struct open_file *listeners;

int packet_open(unsigned type, uint16_t protocol) {
  if (type != DGRAM && type != RAW) return -94;
  struct net_namespace *ns = cell_current_domain_internal()->net_ns;
  if (cell_egress_restricted() || !cell_ns_capable(ns ? ns->owner : NULL, CAP_NET_RAW)) return -1;
  int fd = cell_fd_socket_create(PACKET_PROTOCOL);
  if (fd < 0) return fd;
  struct open_file *f = cell_fd_file(fd);
  f->packet_address = (struct link_address){.family = PACKET_FAMILY, .protocol = protocol};
  f->packet_type = type;
  f->family_next = listeners;
  listeners = f;
  return fd;
}
void packet_close(struct open_file *file) {
  struct open_file **slot = &listeners;
  while (*slot && *slot != file)
    slot = &(*slot)->family_next;
  if (*slot) *slot = file->family_next;
  dgram_clear_rx(file);
}
static bool valid_index(const struct open_file *file, int index) {
  return index == LO || (index == ETH && !file->net_ns);
}
int packet_bind(struct open_file *file, struct link_address sa) {
  if (sa.family != PACKET_FAMILY) return -22;
  if (sa.index && !valid_index(file, sa.index)) return -19;
  struct link_address *bound = &file->packet_address;
  *bound = (struct link_address){.family = PACKET_FAMILY,
                                 .index = sa.index,
                                 .protocol = sa.protocol ? sa.protocol : bound->protocol,
                                 .hardware = sa.index == LO    ? 772
                                             : sa.index == ETH ? 1
                                                               : 0,
                                 .length = sa.index ? 6 : 0};
  if (sa.index == ETH) kmemcpy(bound->mac, net_local_mac, 6);
  return 0;
}
void packet_deliver(struct net_namespace *ns, int index, const uint8_t *frame, size_t len, bool outgoing,
                    const struct open_file *sender) {
  if (!listeners || len < 14 || len > CELL_DGRAM_RX_CAP) return;
  uint16_t proto;
  kmemcpy(&proto, frame + 12, 2);
  for (struct open_file *f = listeners, *next; f; f = next) {
    next = f->family_next;
    const struct link_address *sa = &f->packet_address;
    if (f == sender || f->net_ns != ns || (sa->index && sa->index != index) || !sa->protocol ||
        (sa->protocol != __builtin_bswap16(ETH_ALL) && sa->protocol != proto))
      continue;
    unsigned skip = f->packet_type == RAW ? 0 : 14;
    if (!dgram_push_rx(f, 0, 0, 0, frame + skip, len - skip)) continue;
    struct link_address *source = &f->dgram_rx_tail->link;
    *source = (struct link_address){.family = PACKET_FAMILY,
                                    .index = index,
                                    .protocol = proto,
                                    .hardware = index == LO ? 772 : 1,
                                    .type = outgoing          ? 4
                                            : frame[0] == 255 ? 1
                                            : (frame[0] & 1)  ? 2
                                                              : 0,
                                    .length = 6};
    kmemcpy(source->mac, frame + 6, 6);
    cell_socket_wake_file(f);
  }
}

int64_t packet_send(struct open_file *file, const struct link_address *sa, const void *data, size_t len) {
  if (cell_egress_restricted()) return -1;
  if (!sa) sa = &file->packet_address;
  if (sa->family != PACKET_FAMILY) return -22;
  if (!valid_index(file, sa->index)) return -19;
  if (file->net_ns && !file->net_ns->lo_up) return -100;
  uint8_t frame[CELL_DGRAM_RX_CAP];
  size_t size = len;
  if (file->packet_type == RAW) {
    if (len < 14) return -22;
    if (len > sizeof(frame)) return -90;
    kmemcpy(frame, data, len);
  } else {
    if (len > sizeof(frame) - 14) return -90;
    if (sa->index == ETH && sa->length != 6) return -22;
    uint16_t protocol = sa->protocol ? sa->protocol : file->packet_address.protocol;
    if (!protocol) return -22;
    kmemcpy(frame, sa->mac, 6);
    if (sa->index == ETH) kmemcpy(frame + 6, net_local_mac, 6);
    else kmemset(frame + 6, 0, 6);
    kmemcpy(frame + 12, &protocol, 2);
    kmemcpy(frame + 14, data, len);
    size += 14;
  }
  if (sa->index == LO) packet_deliver(file->net_ns, LO, frame, size, false, NULL);
  else {
    if (kmemcmp(frame + 6, net_local_mac, 6)) return -1;
    if (!virtio_net_send_frame(frame, size)) return -5;
    packet_deliver(NULL, ETH, frame, size, true, file);
  }
  return len;
}
