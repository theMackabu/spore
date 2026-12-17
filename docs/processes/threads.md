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
