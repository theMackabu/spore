#pragma once
#include "net/address.h"
#include <stddef.h>
void ipv6_init(void);
void ipv6_poll(void);
void ipv6_receive(const uint8_t *frame, size_t len);
bool ipv6_send(net_ip_t dst, uint8_t proto, uint8_t ttl, uint8_t tos, const uint8_t *payload, size_t len);
