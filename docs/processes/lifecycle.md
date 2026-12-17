# The life of a process

Spore calls the state shared by a process's threads a *domain*. It holds the address space,
open files, credentials, working directory, signal actions and resource limits. Each thread
has its own registers, signal mask and wait state. [Domain layout](../../kernel/include/proc/domain.h) · [Threads](threads.md)

In the interactive image, fork creates a child with a copy-on-write address space. Exec
installs the new program and closes descriptors marked close-on-exec. When a child exits,
its parent can collect the status with `wait4`. The [app profile](../host/results.md) allows threads
within its single process. [Process creation](../../kernel/proc/lifecycle/clone.c) · [Child reaping](../../kernel/proc/lifecycle/child.c)

`pidfd_open` resolves a PID in the caller's PID namespace and returns a
close-on-exec descriptor. A process descriptor becomes readable when the last
thread exits. Reaping the process adds a hangup event and detaches the descriptor
from the PID, so a reused number cannot redirect the watch. Use `poll` or
`epoll` for readiness and `wait4` to collect a child's status. `PIDFD_THREAD`
tracks an individual thread. [PID descriptors](../../kernel/proc/fd/pidfd.c)

A `clone3` request supplies a versioned argument structure. Supported fork,
vfork and thread requests can return a pidfd before the new task runs.
Explicit PID assignment and cgroup placement are unsupported.
`pidfd_send_signal` uses the target attached to the descriptor and applies
signal permissions. A `waitid` caller can select a PID, process group, pidfd or
any child. Use `WNOWAIT` to inspect the status before reaping. An orphan goes
to the nearest live ancestor registered as a child subreaper in its PID
namespace, then to the namespace reaper if no such ancestor exists.

`kcmp` compares descriptors, epoll targets, address spaces, descriptor tables,
filesystem contexts and signal handlers for inspectable tasks. IO and SysV
semaphore context comparisons are unsupported. The Linux personality accepts
the fixed address layout flags and the all-ones query.

[Signals](signals.md) · [Snapshots](snapshots.md) · [Credentials and confinement](confinement.md) · [File descriptors](descriptors.md)
