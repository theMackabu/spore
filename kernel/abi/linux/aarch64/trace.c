#include "proc/trace.h"
#include "abi/linux/shared/numbers.h"
#include "abi/linux/shared/signal.h"
#include "abi/linux/shared/usercopy.h"
#include "arch/smp.h"
#include "lib/mem.h"
#include "proc/domain.h"
#include "proc/memory.h"
#include "proc/pid_namespace.h"
#include "proc/process.h"
#include "proc/thread.h"

// A tracee opts in to being observed by its direct parent. There is no
// attach operation, register injection, or access to running tasks.
enum {
  TRACEME = 0,
  PEEKTEXT = 1,
  PEEKDATA = 2,
  CONT = 7,
  DETACH = 17,
  SYSCALL = 24,
  SETOPTIONS = 0x4200,
  GETEVENTMSG = 0x4201,
  GETSIGINFO = 0x4202,
  GETREGSET = 0x4204,
  SEIZE = 0x4206,
  GET_SYSCALL_INFO = 0x420e,
  TRACESYSGOOD = 1,
  TRACEEXEC = 16,
  TRACEEXIT = 64,
  EVENT_EXIT = 6,
  EVENT_EXEC = 4,
  SIGTRAP = 5,
  SIGSTOP = 19,
  EPERM = 1,
  ESRCH = 3,
  EIO = 5,
  EFAULT = 14,
  EINVAL = 22
};
enum stop_kind { RUNNING, ENTRY, EXIT, SIGNAL, EXEC, TERMINATING };

static bool permitted(const struct domain *parent, const struct domain *child) {
  return parent && !parent->zombie && !child->nondumpable && child->parent_id == parent->id &&
         parent->user_ns == child->user_ns && parent->euid == child->uid && parent->euid == child->euid &&
         parent->euid == child->saved_uid && parent->egid == child->gid && parent->egid == child->egid &&
         parent->egid == child->saved_gid && parent->caps == child->caps && parent->filter == child->filter;
}

static void report(struct thread *t, enum stop_kind kind) {
  struct trace_state *tr = &t->trace;
  unsigned sig = kind == SIGNAL ? SIGSTOP : SIGTRAP;
  if ((kind == ENTRY || kind == EXIT) && (tr->options & TRACESYSGOOD)) { sig |= 0x80; }
  if (kind == EXEC && (tr->options & TRACEEXEC)) { sig |= EVENT_EXEC << 8; }
  if (kind == TERMINATING) { sig |= EVENT_EXIT << 8; }
  tr->stop = kind;
  tr->status = (sig << 8) | 0x7f;
  cell_wake_child_waiters(tr->parent);
}

static void suspend(struct thread *t, struct trap_frame *f, enum stop_kind kind) {
  t->wait = (struct thread_wait){.reason = WAIT_TRACE, .target = t->trace.parent};
  t->running_cpu = -1;
  cell_mark_blocked(t);
  report(t, kind);
  cell_schedule(f);
}

static bool trace_exit_event(struct thread *t, const struct trap_frame *f) {
  uint64_t nr = trap_syscall_number(f);
  return (t->trace.options & TRACEEXIT) && (nr == SYS_EXIT_GROUP || nr == SYS_EXIT);
}

bool trace_enter(struct thread *t, struct trap_frame *f) {
  if (!permitted(cell_find_domain(t->trace.parent), t->domain)) {
    trace_forget(t);
    return false;
  }
  if (t->trace.replay) {
    t->trace.replay = false;
    return false;
  }
  if (!t->trace.syscalls && !trace_exit_event(t, f)) { return false; }
  suspend(t, f, t->trace.syscalls ? ENTRY : TERMINATING);
  return true;
}

void trace_leave(struct thread *t, struct trap_frame *f, bool stop, bool exec) {
  suspend(t, f, exec ? EXEC : stop ? SIGNAL : EXIT);
}

void trace_after_wait(struct thread *t) {
  t->wait = (struct thread_wait){.reason = WAIT_TRACE, .target = t->trace.parent};
  cell_mark_blocked(t);
  report(t, EXIT);
}

void trace_forget(struct thread *t) {
  if (t->wait.reason == WAIT_TRACE) {
    if (t->trace.stop == ENTRY || t->trace.stop == TERMINATING) { arch_restart_syscall(&t->tf); }
    cell_resume_wait(t);
    smp_notify();
  }
  t->trace = (struct trace_state){0};
}

static int output(uint64_t address, const void *src, size_t size) {
  return !size || (syscall_user_writable(address, size) && vmm_copy_to_user(syscall_active_as(), address, src, size))
           ? 0
           : -EFAULT;
}

static int64_t syscall_info(struct thread *t, uint64_t cap, uint64_t data) {
  struct {
    uint8_t op, pad[3];
    uint32_t arch;
    uint64_t pc, sp, values[7];
  } info = {.arch = 0xc00000b7, .pc = t->tf.elr_el1, .sp = t->tf.sp_el0};
  size_t size = 24;
  if (t->trace.options & TRACESYSGOOD) {
    if (t->trace.stop == ENTRY) {
      info.op = 1;
      info.values[0] = trap_syscall_number(&t->tf);
      kmemcpy(info.values + 1, t->tf.x, 6 * sizeof(uint64_t));
      size = sizeof(info);
    } else if (t->trace.stop == EXIT) {
      info.op = 2;
      info.values[0] = t->tf.x[0];
      info.values[1] = t->tf.x[0] >= (uint64_t)-4095;
      size = 33;
    }
  }
  int rc = output(data, &info, cap < size ? cap : size);
  return rc ? rc : (int64_t)size;
}

static int regset(struct thread *t, uint64_t type, uint64_t data) {
  struct {
    uint64_t base, len;
  } iov;
  if (type != 1) { return -EINVAL; }
  if (!syscall_user_readable(data, sizeof(iov)) || !vmm_copy_from_user(syscall_active_as(), &iov, data, sizeof(iov))) {
    return -EFAULT;
  }
  uint64_t regs[34];
  kmemcpy(regs, &t->tf, sizeof(regs));
  if (t->trace.stop == ENTRY || t->trace.stop == EXIT) { regs[7] = t->trace.stop == EXIT; }
  if (iov.len > sizeof(regs)) { iov.len = sizeof(regs); }
  int rc = output(iov.base, regs, iov.len);
  return rc ? rc : output(data, &iov, sizeof(iov));
}

int64_t trace_request(uint64_t request, int pid, uint64_t addr, uint64_t data) {
  struct thread *self = cell_current_thread_internal();
  struct domain *d = self->domain;
  if (request == TRACEME) {
    const struct thread *parent = cell_find_thread(d->parent_id);
    if (!parent || parent->trace.parent || self->trace.parent || self->tid != d->id || d->refcount != 1 ||
        d->mm->refcount != 1 || !permitted(cell_find_domain(d->parent_id), d)) {
      return -EPERM;
    }
    self->trace.parent = d->parent_id;
    return 0;
  }
  if (request == SEIZE) { return -EIO; }
  struct thread *t = pid > 0 ? cell_find_thread(pidns_global(pidns_current(), pid)) : NULL;
  if (!t || t->trace.parent != d->id || t->state != THREAD_BLOCKED || t->wait.reason != WAIT_TRACE) { return -ESRCH; }
  if (request == CONT || request == SYSCALL || request == DETACH) {
    if (data && data != SIGSTOP && data != SIGTRAP) { return -EINVAL; }
    if (request == DETACH || !permitted(d, t->domain)) {
      trace_forget(t);
      return 0;
    }
    t->trace.syscalls = request == SYSCALL;
    if (t->trace.stop == EXEC && t->trace.syscalls && (t->trace.options & TRACEEXEC)) {
      report(t, EXIT);
      return 0;
    }
    if (t->trace.stop == ENTRY && trace_exit_event(t, &t->tf)) {
      report(t, TERMINATING);
      return 0;
    }
    if (t->trace.stop == ENTRY || t->trace.stop == TERMINATING) {
      // Return through the original SVC so the syscall runs in the tracee's
      // address space and passes through the normal seccomp checks.
      arch_restart_syscall(&t->tf);
      t->trace.replay = true;
    }
    t->trace.status = 0;
    t->trace.stop = RUNNING;
    cell_resume_wait(t);
    smp_notify();
    return 0;
  }
  if (!permitted(d, t->domain)) { return -EPERM; }
  switch (request) {
  case SETOPTIONS:
    if (data & ~(uint64_t)(TRACESYSGOOD | TRACEEXEC | TRACEEXIT)) { return -EINVAL; }
    t->trace.options = data;
    return 0;
  case GETEVENTMSG: {
    uint64_t msg = t->trace.stop == EXEC ? (unsigned)pid : 0;
    if (t->trace.stop == TERMINATING) { msg = (t->tf.x[0] & 255) << 8; }
    return output(data, &msg, sizeof(msg));
  }
  case GETSIGINFO: {
    struct siginfo64 info = {.fields = {.si_signo = t->trace.stop == SIGNAL ? SIGSTOP : SIGTRAP, .si_code = 0}};
    return output(data, &info, sizeof(info));
  }
  case GET_SYSCALL_INFO:
    return syscall_info(t, addr, data);
  case GETREGSET:
    return regset(t, addr, data);
  case PEEKTEXT:
  case PEEKDATA: {
    uint64_t word;
    if (!cell_domain_ensure_user_range(t->domain, addr, sizeof(word), VMM_ACCESS_READ) ||
        !vmm_copy_from_user(cell_domain_as(t->domain), &word, addr, sizeof(word))) {
      return -EIO;
    }
    return output(data, &word, sizeof(word));
  }
  default:
    return -EIO;
  }
}
