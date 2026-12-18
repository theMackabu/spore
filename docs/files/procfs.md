# Reading live state through /proc

Reading `/proc/self/status` resolves `self` to the caller's PID and formats the process's
current state. Numeric PID directories expose entries such as `cmdline`, `cwd`, `exe`,
`fd` and `task`. Thread directories use the owning process and a live thread ID.
[Path lookup](../../kernel/fs/procfs/lookup.c) · [Process reads](../../kernel/fs/procfs/read.c)

System-wide entries include `/proc/meminfo`, `/proc/cpuinfo`, `/proc/mounts` and
`/proc/kmsg`. Programs such as `ps` and `htop` can inspect this state using ordinary file
operations. [Proc formatting](../../kernel/fs/procfs/format.c) · [Boot entries](../../kernel/fs/ramfs/boot.c)

Generated records such as `stat`, `status` and `maps` keep a snapshot from the
first read through EOF. Duplicated descriptors share it. Seek back to byte zero
or reopen the file for a new sample. Streams such as `kmsg` retain their own
read behavior.

## Reading another process

A worker's `comm` name belongs to that thread. The process directory shows the
leader's name. A descriptor link identifies the target process's open file, so
duplicate sockets share an inode and independent sockets have different inodes.
Spore checks credentials, dumpability and namespace capabilities for sensitive
reads. Inspecting another process's descriptors does not grant permission to
reopen them.

The `maps` reader walks the target's virtual memory areas. File names are captured
at mapping time. A later rename can leave the old path in the listing. The `smaps`
reader reports size, page size, resident memory, proportional memory, anonymous
memory and swap. Proportional memory uses page reference counts, excluding the
cache's own reference. The rollup combines those counts across the process.
[Mapping formatter](../../kernel/fs/procfs/maps.c) · [Page accounting](../../kernel/mm/vmm.c)

## Scope of the Linux interfaces

- The socket tables and routing dumps use the caller's network namespace for
  procfs and the socket's namespace for netlink. Link, IPv4 and IPv6 address and route
  dumps support the standard diagnostic commands. The socket diagnostic netlink
  interface supplies TCP, UDP, Unix and netlink socket records for `ss`. The
  `sockstat` and `snmp` entries under `/proc/net` supply summary counts.
  The `tcp6` and `udp6` tables contain IPv6 sockets, including mapped peers.
  The raw IP tables have headers only. [Socket tables](../../kernel/fs/procfs/net.c) · [Routing messages](../../kernel/net/socket/route.c)
- The block device numbers in `/proc/partitions` and `/proc/self/mountinfo` match
  the disk entries under `/sys/dev/block`. The guest uses the virtio device capacity
  and read-only flag for `lsblk`. [Disk entries](../../kernel/fs/ramfs/boot.c)
- Spore exposes one root cgroup. The process and thread lists contain visible
  IDs. The controller lists are empty. Spore stores and inherits `oom_score_adj`
  but has no Linux OOM victim selector.
- Process I/O counters cover read and write calls, including positioned and
  vector calls. The storage byte counters count ext2 transfers through regular
  file I/O, including cache hits. Disk statistics count ext2 block transfers.
  Interrupt statistics count scheduler timer deliveries.
- `/proc/version` uses the Linux version prefix and reports the Spore release.
  `/proc/cmdline` shows the Limine command line. When the loader supplies none,
  the kernel reports the initial executable as `init=PATH`.
- `/proc/sys/fs/file-max` reports the system-wide open file pool capacity chosen
  at boot. A process's descriptor limit is listed separately in `/proc/self/limits`.
- `/proc/kallsyms` lists names and types with addresses masked for all readers.
  Native kernels use the linked ELF symbol table. The hosted Wasm kernel uses
  its compiled kernel archive. [Symbol generation](../../tools/build/lib.rs)

[Process accounting](../../kernel/proc/sched/accounting.c) · [Filesystem routing](vfs.md)
