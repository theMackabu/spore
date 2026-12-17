# Clocks, system information and randomness

`clock_gettime` uses the architectural counter for monotonic time and the boot epoch for wall
time. Spore has no suspend or clock discipline, so boottime and raw monotonic time use the
same counter as monotonic time. The coarse clocks round down to 10 ms. The scheduler,
`/proc/uptime`, process start times and `sysinfo` use that counter even when timer
interrupts arrive late.

CPU clocks accumulate time at user, kernel and idle transitions. A process clock sums
the time charged to its threads. The accounting code converts to 100 Hz ticks for
`times` and `/proc/stat` and to microseconds for `getrusage`. [Clocks](../../kernel/abi/linux/shared/time/clock.c) · [Sleep](../../kernel/abi/linux/shared/time/sleep.c) · [Scheduling](../processes/threads.md)

`uname` returns the configured system name, hostname and release. `sysinfo` reports uptime,
process count and memory totals. [System information](../../kernel/abi/linux/shared/system/info.c) · [Procfs](../files/procfs.md)

`getrandom`, `/dev/random` and `/dev/urandom` draw from the kernel's ChaCha generator.
Startup mixes in boot values, the CPU counter and hardware random words when RNDR succeeds.
The generator rekeys after producing output. [Generator](../../kernel/lib/random.c) · [Hardware entropy](../../kernel/arch/aarch64/entropy.c)

## Linux sandbox interfaces

`PR_SET_NO_NEW_PRIVS` survives fork, thread creation and exec. Spore tracks Linux effective,
permitted, inheritable and bounding capability sets. The Linux syscall entry points on
AArch64, x86-64 and RISC-V evaluate seccomp filters before translating syscall numbers.
The supported classic BPF instructions load a word from `seccomp_data`, mask it, jump,
and return allow, errno or kill-process. Spore rejects unsupported filter programs at
installation. [Seccomp](../../kernel/proc/policy/seccomp.c) · [Capabilities](../../kernel/proc/policy/capabilities.c)

A process can enable memory-deny-write-execute with `PR_SET_MDWE` and query it
with `PR_GET_MDWE`. All threads sharing the address space see the same mask. With
`PR_MDWE_REFUSE_EXEC_GAIN`, a new mapping may start executable only if it is
read-only or execute-only. A mapping that loses execute permission cannot regain
it through `mprotect`. Once enabled, the mask is fixed for that address space.
Fork and exec inherit the protection unless `PR_MDWE_NO_INHERIT` is set.
[Process controls](../../kernel/abi/linux/shared/proc/control.c) · [Mapping permissions](../../kernel/proc/memory/mappings.c)

A single-threaded unprivileged process with `no_new_privs` and matching real, effective
and saved IDs can create a user namespace and map its own UID and GID once. Writing
`deny` to `/proc/self/setgroups` precedes the GID mapping. A private UTS namespace
isolates hostname and domain name. Spore rejects nested user namespaces and unsupported
namespace combinations. Bubblewrap's mount, PID, IPC and network isolation remain
unimplemented. [User namespaces](../../kernel/proc/lifecycle/user_namespace.c) · [UTS namespaces](../../kernel/proc/lifecycle/uts.c)
