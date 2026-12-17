#include "net/net.h"
#include "drivers/virtio_net.h"
#include "fs/procfs_format.h"
#include "lib/kstr.h"
#include "lib/mem.h"
#include "net/socket.h"
#include "net/unix.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/user_namespace.h"
#include "stream.h"

static void append_address(char *buf, size_t cap, size_t *n, bool v6, net_ip_t address) {
  if (!v6) {
    proc_append_hex_digits(buf, cap, n, address, 8);
    return;
  }
  uint32_t words[4];
  net_to_v6(address, (uint8_t *)words);
  for (int i = 0; i < 4; i++)
    proc_append_hex_digits(buf, cap, n, words[i], 8);
}

static size_t socket_line(char *buf, size_t cap, const struct open_file *f, enum ramfs_device kind, unsigned slot) {
  size_t n = 0;
  bool datagram = f->type == OPEN_SOCKET && f->socket_proto == UNIX_DGRAM_PROTOCOL;
  if (kind == RAMFS_DEV_NET_UNIX) {
    if (!datagram && f->type == OPEN_SOCKET) { return 0; }
    proc_append_str(buf, cap, &n, "0000000000000000: ");
    proc_append_hex_digits(buf, cap, &n, f->refcount, 8);
    proc_append_str(buf, cap, &n, f->type == OPEN_UNIX_LISTENER ? " 00000000 00010000 " : " 00000000 00000000 ");
    proc_append_str(buf, cap, &n, datagram ? "0002 " : "0001 ");
    proc_append_str(buf, cap, &n, (!datagram && f->unix_connected) ? "03 " : "01 ");
    proc_append_u64(buf, cap, &n, f->file_id);
    const struct unix_name *name = &f->unix_local;
    if (name->len) {
      proc_append_char(buf, cap, &n, ' ');
      size_t len = name->len - (name->bytes[0] != 0);
      for (size_t i = 0; i < len; ++i) {
        proc_append_char(buf, cap, &n, name->bytes[i] ? name->bytes[i] : '@');
      }
    }
    proc_append_char(buf, cap, &n, '\n');
    return n;
  }
  bool tcp = kind == RAMFS_DEV_NET_TCP || kind == RAMFS_DEV_NET_TCP6;
  bool v6 = kind == RAMFS_DEV_NET_TCP6 || kind == RAMFS_DEV_NET_UDP6;
  if (f->type != OPEN_SOCKET || f->inet6 != v6) return 0;
  if (f->type != OPEN_SOCKET || f->socket_proto != (tcp ? NET_IP_TCP : NET_IP_UDP)) { return 0; }
  uint16_t port = tcp ? f->tcp_local_port : f->udp_local_port;
  unsigned state = tcp ? tcp_linux_state(f) : (f->udp_connected ? 1 : 7);
  if (!port || (tcp && state == 7)) { return 0; }
  net_ip_t peer = tcp ? f->tcp_remote_ip : f->udp_remote_ip;
  net_ip_t local = f->bound_ip;
  if (!local && peer) {
    struct net_config cfg;
    net_get_config(&cfg);
    local = net_is_loopback_addr(peer) ? peer : net_is_v6(peer) ? NET_LOCAL6 : cfg.local_ip;
  }
  proc_append_str(buf, cap, &n, "  ");
  proc_append_u64(buf, cap, &n, slot);
  proc_append_str(buf, cap, &n, ": ");
  append_address(buf, cap, &n, v6, local);
  proc_append_char(buf, cap, &n, ':');
  proc_append_hex_digits(buf, cap, &n, port, 4);
  proc_append_char(buf, cap, &n, ' ');
  append_address(buf, cap, &n, v6, peer);
  proc_append_char(buf, cap, &n, ':');
  proc_append_hex_digits(buf, cap, &n, tcp ? f->tcp_remote_port : f->udp_remote_port, 4);
  proc_append_char(buf, cap, &n, ' ');
  proc_append_hex_digits(buf, cap, &n, state, 2);
  proc_append_char(buf, cap, &n, ' ');
  proc_append_hex_digits(buf, cap, &n, tcp ? f->tcp_tx_bytes : 0, 8);
  proc_append_char(buf, cap, &n, ':');
  proc_append_hex_digits(buf, cap, &n,
                         tcp ? (state == 10 ? f->tcp_pending_count : tcp_rx_available(f)) : f->dgram_rx_bytes, 8);
  proc_append_str(buf, cap, &n, " 00:00000000 00000000 ");
  proc_append_u64(buf, cap, &n, userns_visible(cell_current_domain_internal()->user_ns, false, f->socket_uid));
  proc_append_str(buf, cap, &n, " 0 ");
  proc_append_u64(buf, cap, &n, f->file_id);
  proc_append_char(buf, cap, &n, '\n');
  return n;
}

static int64_t socket_totals(const struct proc_read *out, bool snmp) {
  unsigned total = 0, tcp = 0, active = 0, established = 0, udp = 0;
  for (const struct open_file *f = socket_first(); f; f = f->proc_next) {
    if (f->net_ns != out->domain->net_ns) { continue; }
    ++total;
    if (f->type != OPEN_SOCKET) { continue; }
    if (f->socket_proto == NET_IP_UDP && f->udp_local_port) { ++udp; }
    if (f->socket_proto != NET_IP_TCP) { continue; }
    ++tcp;
    unsigned state = tcp_linux_state(f);
    if (state != 7) { ++active; }
    if (state == 1 || state == 8) { ++established; }
  }
  char text[256];
  size_t n = 0;
  if (snmp) {
    proc_append_str(text, sizeof(text), &n, "Tcp: CurrEstab\nTcp: ");
    proc_append_u64(text, sizeof(text), &n, established);
  } else {
    proc_append_str(text, sizeof(text), &n, "sockets: used ");
    proc_append_u64(text, sizeof(text), &n, total);
    proc_append_str(text, sizeof(text), &n, "\nTCP: inuse ");
    proc_append_u64(text, sizeof(text), &n, active);
    proc_append_str(text, sizeof(text), &n, " orphan 0 tw 0 alloc ");
    proc_append_u64(text, sizeof(text), &n, tcp);
    proc_append_str(text, sizeof(text), &n, "\nUDP: inuse ");
    proc_append_u64(text, sizeof(text), &n, udp);
  }
  proc_append_char(text, sizeof(text), &n, '\n');
  return read_text_device(out, text, n);
}

int64_t read_sockets(struct proc_read cursor, enum ramfs_device kind) {
  if (kind == RAMFS_DEV_NET_IF_INET6) {
    const struct net_namespace *ns = cursor.domain->net_ns;
    const char *lo = "00000000000000000000000000000001 01 80 10 80       lo\n";
    const char *eth = "fec00000000000000000000000000015 02 40 40 80     eth0\n";
    if (!ns || ns->lo_address) proc_emit(&cursor, lo, kstrlen(lo));
    if (!ns) proc_emit(&cursor, eth, kstrlen(eth));
    return cursor.copied;
  }
  if (kind == RAMFS_DEV_NET_SOCKSTAT || kind == RAMFS_DEV_NET_SNMP) {
    return socket_totals(&cursor, kind == RAMFS_DEV_NET_SNMP);
  }
  const char *header =
    kind == RAMFS_DEV_NET_UNIX
      ? "Num       RefCount Protocol Flags    Type St Inode Path\n"
      : "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt uid timeout inode\n";
  proc_emit(&cursor, header, kstrlen(header));
  if (kind == RAMFS_DEV_NET_EMPTY) { return cursor.copied; }
  unsigned slot = 0;
  for (const struct open_file *f = socket_first(); f && cursor.len; f = f->proc_next) {
    if (f->net_ns != cursor.domain->net_ns) { continue; }
    char line[512];
    size_t length = socket_line(line, sizeof(line), f, kind, slot);
    if (!length) { continue; }
    proc_emit(&cursor, line, length);
    ++slot;
  }
  return cursor.copied;
}

int64_t read_interface(const struct proc_read *out, const struct vfs_node *node) {
  bool lo = node->device == RAMFS_DEV_SYS_NET_LO;
  const struct net_namespace *ns = out->domain->net_ns;
  if (!lo && ns) { return -2; }
  struct net_config cfg;
  net_get_config(&cfg);
  bool up = lo ? (!ns || ns->lo_up) : cfg.local_ip != 0;
  const char *attr = node->ramfs.name;
  char text[40];
  size_t len = 0;
  if (str_eq(attr, "address")) {
    for (int i = 0; i < 6; ++i) {
      if (i) { proc_append_char(text, sizeof(text), &len, ':'); }
      proc_append_hex_digits(text, sizeof(text), &len, lo ? 0 : net_local_mac[i], 2);
    }
  } else if (str_eq(attr, "operstate")) {
    proc_append_str(text, sizeof(text), &len, up ? "up" : "down");
  } else if (str_eq(attr, "flags")) {
    proc_append_hex(text, sizeof(text), &len, (lo ? 8 : 0x1002) | up, 4);
  } else {
    unsigned value = 0;
    if (str_eq(attr, "ifindex")) {
      value = lo ? 1 : 2;
    } else if (str_eq(attr, "type")) {
      value = lo ? 772 : 1;
    } else if (str_eq(attr, "mtu")) {
      value = lo ? 65536 : 1500;
    } else if (str_eq(attr, "carrier")) {
      value = up;
    } else if (str_eq(attr, "tx_queue_len")) {
      value = lo ? 0 : VIRTIO_NET_QUEUE_SIZE;
    }
    proc_append_u64(text, sizeof(text), &len, value);
  }
  proc_append_char(text, sizeof(text), &len, '\n');
  return read_text_device(out, text, len);
}
