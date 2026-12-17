# Scheduling threads

On a scheduling pass each CPU scans thread slots starting after the current thread. It picks
a runnable thread that is free to run on that CPU and restores its saved context. A blocked
thread records what it is waiting for. Completing that wait installs the result and makes
the thread runnable again. [Scheduler](../../kernel/proc/sched/thread.c) · [Wait states](../../kernel/proc/sched/wait.c)

Each thread inherits the creator's CPU mask and nice level. The scheduler
skips threads outside the current CPU's mask. Each eligible thread earns
`20 - nice` credits per scan and spends 40 per dispatch. This gives niceness
19 a nonzero share while favoring lower nice values under contention. Use
`taskset -pc PID` to inspect affinity and `nice -n 5 COMMAND` to launch a job.
The guest's musl build forwards scheduler queries to Spore.
[Affinity and priority](../../kernel/abi/linux/shared/proc/affinity.c)

Timer ticks account for CPU use, enforce domain CPU budgets and wake timed waits. A futex
lets threads in the same domain sleep on a user-space word. A wake matches its address
and bitset, and requeue can move waiters to another address. [Accounting](../../kernel/proc/sched/accounting.c) · [Futexes](../../kernel/proc/sched/futex.c)

A `futex_waitv` request checks up to 128 32-bit words and sleeps on one
wait record. A wake returns the matching index. A timeout or interruption
removes the entire vector.

[CPU startup](../kernel/cpus.md) · [I/O readiness](events.md) · [Process lifecycle](lifecycle.md)

## Runtime and profiling interfaces

Threads can register a 32-byte restartable sequence area. Spore updates
the CPU fields and checks the abort signature before redirecting an
interrupted critical section. [Restart handling](../../kernel/proc/sched/rseq.c)

`perf_event_open` provides per-thread software counters for task and CPU
time, faults and switches. Read the descriptor or use the enable, disable
and reset ioctls. Hardware events, sampling and groups are unsupported.
`process_vm_readv` accepts the caller's own memory or an existing
consenting tracee under Spore's tracing checks. The `bpf` interface supports
array and hash data maps, including iteration and freezing. Program loading
and attachment are unsupported. Each map can allocate up to 1 MiB, with a
16 MiB total limit.
