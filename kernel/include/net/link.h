#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
struct open_file;
struct net_namespace;
struct link_address {
  uint16_t family, protocol;
  int32_t index;
  uint16_t hardware;
  uint8_t type, length, mac[8];
};
enum { PACKET_FAMILY = 17, PACKET_PROTOCOL = 254 };
int packet_open(unsigned type, uint16_t protocol);
int packet_bind(struct open_file *file, struct link_address sa);
void packet_close(struct open_file *file);
int64_t packet_send(struct open_file *file, const struct link_address *sa, const void *data, size_t len);
void packet_deliver(struct net_namespace *ns, int index, const uint8_t *frame, size_t len, bool outgoing,
                    const struct open_file *sender);
bool net_send_ethernet(const void *frame, uint32_t len);
