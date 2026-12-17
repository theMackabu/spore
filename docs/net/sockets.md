# Internet sockets

The Linux socket handlers decode the address family, socket type, flags and user buffers.
An IPv4 or IPv6 socket gets an open file in the process's descriptor table. The kernel checks
egress policy when sending to a destination. [Socket ABI](../../kernel/abi/linux/shared/net/socket.c) · [Confinement](../processes/confinement.md)

UDP binds a local port, assigning an ephemeral one when requested. Received datagrams
queue on the destination socket and retain their message boundaries. A connected UDP
socket records its default peer. ICMP echo uses a datagram socket too.
[UDP ports](../../kernel/net/socket/udp.c) · [Datagram queues](../../kernel/net/socket/datagram.c)

Unix stream and datagram sockets support abstract names, including embedded
zero bytes. The address length is significant and the network namespace owns
the name. Binding a family alone requests automatic naming.
[Unix sockets](../../kernel/net/socket/unix.c)

`sendmmsg` and `recvmmsg` share the existing message transfer paths. A batch
reports the number of completed messages and writes each length separately.
`TCP_INFO` and socket diagnostics return a 104-byte TCP information prefix.
Fields without corresponding counters remain zero. Routing netlink accepts
`NETLINK_EXT_ACK` for extended error messages.

## IPv6 and link sockets

An IPv6 wildcard listener can accept IPv4 peers as mapped addresses.
Set `IPV6_V6ONLY` before binding to keep the port spaces separate.
The guest has `::1` and, in the default network namespace, `fec0::15/64`
on eth0. The IPv6 router is `fec0::2` on QEMU's default user network.
The guest discovers next-hop Ethernet addresses, verifies TCP, UDP and
ICMPv6 checksums, and sends TCP segments sized for a 1,500-byte MTU.
External IPv6 requires an IPv6 route on the host. The guest uses a fixed
prefix and gateway. Router advertisements, extension headers, fragmentation
and general multicast routing are unsupported. The IPv4 egress allowlist
does not authorize IPv6 destinations.
[IPv6 transport](../../kernel/net/ipv6.c)

`AF_PACKET` supports raw and datagram descriptors on the guest's virtual
interfaces. Opening one requires `CAP_NET_RAW` in the governing user
namespace and unrestricted egress. A bind selects the interface and Ethernet
protocol. Raw Ethernet sends must use the guest's source MAC. Loopback
delivers link frames sent through packet sockets. Ordinary loopback IP
traffic takes a direct transport path. Promiscuous mode and packet rings
are unsupported. [Link sockets](../../kernel/net/socket/link.c)

[TCP streams](tcp.md) · [Packet routing](ipv4.md) · [Socket options](../../kernel/abi/linux/shared/net/options.c) · [Blocking socket I/O](../../kernel/net/socket/wait.c)
