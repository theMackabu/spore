#include "abi/linux/aarch64/syscall.h"
#include "abi/linux/shared/dispatch.h"
#include "abi/linux/shared/numbers.h"
#include "arch/regs.h"
#include "proc/domain.h"
#include "proc/pid_namespace.h"
#include "proc/seccomp.h"
#include "proc/signal.h"
#include "proc/thread.h"

void linux_aarch64_syscall(struct trap_frame *frame) {
  uint64_t nr = trap_syscall_number(frame);
  struct thread *t = cell_current_thread_internal();
  if (t->trace.parent && trace_enter(t, frame)) { return; }
  bool tracing = t->trace.parent != 0;
  bool stop = tracing && ((nr == SYS_KILL && (int)frame->x[0] == pidns_self_view(t->domain->id) && frame->x[1] == 19) ||
                          (nr == SYS_TKILL && (int)frame->x[0] == pidns_self_view(t->tid) && frame->x[1] == 19) ||
                          (nr == SYS_TGKILL && (int)frame->x[1] == pidns_self_view(t->tid) && frame->x[2] == 19));
  int64_t result;
  if (seccomp_check(frame, nr, frame->x, &result)) { result = linux_dispatch(frame, nr, frame->x); }
  if (result != CELL_SWITCHED) {
    trap_set_result(frame, (uint64_t)result);
    if (tracing && (t->trace.syscalls || (stop && !result))) {
      trace_leave(t, frame, stop && !result, false);
    } else {
      (void)cell_deliver_pending_signals_current(frame);
    }
  } else if (tracing && t == cell_current_thread_internal() && t->state == THREAD_RUNNABLE) {
    // Signal frame changes and exec can replace the registers without
    // switching tasks. They still complete the traced syscall.
    if (nr == SYS_EXECVE || t->trace.syscalls) { trace_leave(t, frame, false, nr == SYS_EXECVE); }
  }
}
