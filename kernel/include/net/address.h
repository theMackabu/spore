#pragma once
#include <stdbool.h>
#include <stdint.h>

// Keep IPv4 in its original network-order low word. The high 96 bits
// encode the IPv6 prefix relative to ::ffff:0:0, so mapped peers share
// the very same connection keys as native IPv4 peers. Zero is wildcard.
typedef unsigned __int128 net_ip_t;
#define NET_MAPPED_PREFIX ((net_ip_t)0xffff << 112)
#define NET_LOOP6 (NET_MAPPED_PREFIX | 0x01000000u)
#define NET_LOCAL6 (NET_MAPPED_PREFIX | ((net_ip_t)0xc0fe << 32) | 0x15000000u)
static inline bool net_is_v6(net_ip_t ip) {
  return ip > UINT32_MAX;
}
static inline net_ip_t net_from_v6(const uint8_t addr[16]) {
  net_ip_t raw;
  __builtin_memcpy(&raw, addr, 16);
  return raw ? ((raw << 32) | (raw >> 96)) ^ NET_MAPPED_PREFIX : 0;
}
static inline void net_to_v6(net_ip_t ip, uint8_t addr[16]) {
  net_ip_t v = ip ? ip ^ NET_MAPPED_PREFIX : 0;
  v = (v >> 32) | (v << 96);
  __builtin_memcpy(addr, &v, 16);
}
static inline bool net_loopback(net_ip_t ip) {
  return net_is_v6(ip) ? ip == NET_LOOP6 : (ip & 255) == 127;
}
