# Linux system calls

AArch64, RV64 and x86-64 feed a common Linux dispatcher. CPU entry code reads the guest registers and translates architecture-specific syscall numbers and argument layouts. The dispatcher applies process policy and calls the same handlers for memory, file descriptors, processes and sockets. It returns `EPERM` for a denied call and records unknown calls before returning `ENOSYS`. [Dispatcher](../../kernel/abi/linux/shared/dispatch.c) · [Guest support](../ports.md)

| Guest operation | Kernel subsystem |
| --- | --- |
| Open a path or read a descriptor | [VFS](../files/vfs.md) and [descriptor I/O](../processes/descriptors.md) |
| Map memory or execute an ELF | [Virtual memory](../memory/faults.md) and [loader](elf.md) |
| Clone, signal or wait for a task | [Processes](../processes/lifecycle.md) |
| Send a message or wait for a socket | [Sockets](../net/sockets.md) and [readiness](../processes/events.md) |
| Read clocks, system information or random bytes | [Time and kernel services](services.md) |

Spore-specific calls cover snapshots, policy, CPU budgets, shutdown and network configuration.
[Linux syscall numbers by CPU](../../kernel/abi/linux/syscalls.def) · [Spore call numbers](../../kernel/abi/linux/shared/numbers.h) · [Confinement](../processes/confinement.md)

Linux applications can also submit batches through io_uring. [Ring operations and limits](io-uring.md)

## Files and memory

`openat2` and the matching io_uring operation use the same argument validation.
The [path walker](../../kernel/fs/vfs/walk.c) checks scoped roots, directory
boundaries, symlinks, proc links and mount crossings. A cache-only lookup
can return `EAGAIN` when a component is unavailable.

`sendfile`, `copy_file_range`, `splice` and `tee` use a bounded staging page.
Callers should loop on short transfers. `tee` leaves the source pipe intact.
Open-file-description locks survive descriptor duplication and release on
the final close. [Transfers](../../kernel/abi/linux/shared/fd/transfer.c) ·
[Record locks](../../kernel/proc/fd/record_lock.c)

`mincore` reports presence without faulting the queried pages in. For files
owned by another user, the result masks cache residency. `fadvise64` can
prefetch pages or discard clean, unreferenced pages.

## Tracing a command

On AArch64, a single-threaded child can use `PTRACE_TRACEME` to opt in to tracing
by its direct parent. Spore checks credentials, dumpability and process policy.
The tracer uses `wait4` to observe stops and can inspect registers and memory while
the child is stopped. Each stop includes current resource usage when requested.
Traced execs ignore set-user-ID and set-group-ID bits.

The fork, vfork and clone options extend tracing to newly created descendants
and threads. The tracer receives the new task ID and its initial stop. The
process that created the child can still wait for its exit status independently.

The native AArch64 kernel also supports breakpoints and single steps for library
tracing. Breakpoints use a private copy of each affected read-only executable page.
Spore restores the original pages on detach and before sharing or cloning the address
space. Attaching to an existing process, changing register
values and arbitrary memory writes are unsupported. [AArch64 tracing](../../kernel/abi/linux/aarch64/trace.c)
