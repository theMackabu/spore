# Internet sockets

The Linux socket handlers decode the address family, socket type, flags and user buffers.
An IPv4 socket gets an open file in the process's descriptor table. The kernel checks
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

[TCP streams](tcp.md) · [Packet routing](ipv4.md) · [Socket options](../../kernel/abi/linux/shared/net/options.c) · [Blocking socket I/O](../../kernel/net/socket/wait.c)
