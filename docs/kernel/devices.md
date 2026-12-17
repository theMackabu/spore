# Guest devices

The AArch64 platform maps QEMU's device registers before the kernel starts the drivers.
[Device mapping](../../kernel/arch/aarch64/platform.c) · [QEMU configuration](../host/qemu.md)

| Device | What passes through it |
| --- | --- |
| [PL011 UART](../../kernel/drivers/pl011.c) | Early boot output and the guest [serial terminal](terminal.md) |
| [Virtio console](../../kernel/drivers/virtio_console.c) | Kernel output when configured for it, or [app status records](../host/results.md) |
| [Virtio block](../../kernel/drivers/virtio_blk.c) | Reads and writes for the [ext2 disk](../files/ext2.md) |
| [Virtio network](../../kernel/drivers/virtio_net.c) | Ethernet frames exchanged with the [IPv4 stack](../net/ipv4.md) |

The root-owned `/dev` directory has mode 0755. Shared memory remains writable under
`/dev/shm` with mode 1777. The fd and standard stream links resolve through the
caller's `/proc/self/fd` directory. The serial console is `/dev/ttyS0`, with `/dev/ttys0`
retained as a compatibility link. `/dev/procinfo` links to `/proc/procinfo`.

Kernel messages accumulate in a 16 KiB circular buffer. Both `/proc/kmsg` and
the Linux syslog syscall expose that buffer to the initial namespaces. The syscall
supports buffer sizing, reading the latest messages and privileged clearing.

The `/dev/kmsg` character device returns one record per read, including priority,
sequence number and microseconds since boot. Each open file tracks its own
position. Use `O_NONBLOCK` to get `EAGAIN` at the end of the log. If unread
records have been overwritten, a read returns `EPIPE` and the next read starts
at the oldest retained record. Routine exec and exit calls do not log messages.
[Kernel log](../../kernel/lib/klog.c) · [Device reads and writes](../../kernel/proc/fd/kmsg.c) · [Procfs](../files/procfs.md)
