# Pipes and waiting for I/O

Anonymous pipes and named FIFOs carry bytes through a page ring. A blocking reader can
sleep until data arrives or the writers close. A blocking writer can sleep until space
opens up. An eventfd carries a 64-bit counter. A read drains the counter, or takes one
in semaphore mode. [Pipes and FIFOs](../../kernel/proc/fd/pipe.c) · [Event counters](../../kernel/proc/events/eventfd.c)

Poll and select check readiness across a supplied descriptor set. An epoll descriptor
keeps its interest list across calls. When a watched file changes state, epoll can wake
a thread waiting for events. [Poll and select](../../kernel/proc/events/poll.c) · [Epoll](../../kernel/proc/events/epoll.c)

Pipes start at 64 KiB. `F_SETPIPE_SZ` rounds up to a power of two from 4 KiB
through 1 MiB. A shrink that cannot hold all unread bytes fails with `EBUSY`.
`F_GETPIPE_SZ` reads the shared capacity from either end.

`epoll_pwait2` takes a timespec and optional signal mask. Timerfds support
monotonic, boot and real time. Reads return a 64-bit expiration count shared
by descriptor aliases. The scheduler checks sleeping tasks on 10 ms ticks.
[Timers](../../kernel/abi/linux/shared/time/timer.c)

[File descriptors](descriptors.md) · [Filesystem notifications](../files/notify.md) · [Thread waits](threads.md)

## Interprocess communication

IPC keys and queue names belong to an IPC namespace. `setns` accepts a
namespace descriptor or a pidfd and validates ownership before switching.
Each guest can have up to 1,024 named queues and System V objects combined.

* System V shared memory uses anonymous tmpfs files. Removing an ID drops
  its lookup entry immediately. Existing mappings retain the pages through
  fork until detach, unmap or exit.
* A semaphore set holds up to 256 counters. `semop` and `semtimedop`
  apply up to 500 operations together, including wait-for-zero and
  process exit adjustments with `SEM_UNDO`.
* System V messages hold up to 8 KiB each and 16 KiB per queue. Receivers
  select by type or arrival order.
* POSIX queues hold up to ten 8 KiB messages in descending priority order,
  preserving arrival order within each priority. They support timed waits,
  poll, epoll and one-shot signal notification. Unlink removes the name
  while existing descriptors continue to work.

[IPC regression tests](../../userland/tests/integration/ipc.c)
