# Delivering a signal

A domain holds signal dispositions and process-directed pending signals. Individual threads
hold their own masks and pending signals. On delivery the kernel checks the disposition.
For a user handler it builds an AArch64 signal frame containing the saved context, then
resumes the thread at the handler. Signal return restores the interrupted context.
[Signal handling](../../kernel/proc/lifecycle/signal.c) · [Signal frame](../../kernel/arch/aarch64/signal_frame.c)

`sigqueue` and thread-directed queued signals carry values through signal
handlers, `sigtimedwait` and `signalfd`. Pending instances of an ordinary
signal coalesce. Queued real-time signals retain their values in FIFO order
within a signal number. POSIX timers can target a process or a thread and
record overruns when the previous notification is still pending. Exec
discards the process's POSIX timers. [Timers](../../kernel/abi/linux/shared/time/timer.c)

A foreground terminal interrupt and an unresolvable memory fault both reach this path.
A fatal signal in the single-app profile goes back to the host as an [app result](../host/results.md).
[Terminal input](../kernel/terminal.md) · [Page faults](../memory/faults.md)

## Stopping and continuing jobs

`SIGSTOP` suspends the whole process. The default action for `SIGTSTP`,
`SIGTTIN` and `SIGTTOU` does the same. A stopped task shows state `T`
in procfs. A ptrace stop still shows `t`. The scheduler preserves each
thread's blocked operation and reports the stop when no CPU is executing
the job. While stopped, ordinary signals remain pending. `SIGKILL` still
terminates immediately and `SIGCONT` resumes the job even when blocked or
ignored. A pending fatal signal can then terminate the job before it runs
another user instruction. The parent can still collect the continuation
with `waitid(WCONTINUED)` until it reaps the child.

In `/proc/<pid>/status`, `SigPnd` shows signals pending for the thread,
`ShdPnd` shows process-wide pending signals, and `SigBlk` shows the
thread's blocked mask.

A parent can observe transitions with `waitpid` using `WUNTRACED` and
`WCONTINUED`, or `waitid` using `WSTOPPED` and `WCONTINUED`. Passing
`WNOWAIT` to `waitid` leaves the event available. `SA_NOCLDSTOP` suppresses
the corresponding `SIGCHLD` notifications without suppressing wait results.
