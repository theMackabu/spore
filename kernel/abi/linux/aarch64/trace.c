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

// Tracing starts with an opt-in child. Only creation events in that tree
// can extend the relationship. Attaching to existing tasks is unsupported.
enum {
  TRACEME = 0,
  PEEKTEXT = 1,
  PEEKDATA = 2,
  POKETEXT = 4,
  CONT = 7,
  SINGLESTEP = 9,
  DETACH = 17,
  OLDSETOPTIONS = 21,
  SYSCALL = 24,
  SETOPTIONS = 0x4200,
  GETEVENTMSG = 0x4201,
  GETSIGINFO = 0x4202,
  GETREGSET = 0x4204,
  SETREGSET = 0x4205,
  SEIZE = 0x4206,
  GET_SYSCALL_INFO = 0x420e,
  TRACESYSGOOD = 1,
  TRACEFORK = 1 << TRACE_FORK,
  TRACEVFORK = 1 << TRACE_VFORK,
  TRACECLONE = 1 << TRACE_CLONE,
  TRACEEXEC = 16,
  TRACEEXIT = 64,
  EVENT_EXIT = 6,
  EVENT_EXEC = 4,
  SIGTRAP = 5,
  SIGSTOP = 19,
  EAGAIN = 11,
  EPERM = 1,
  ESRCH = 3,
  EIO = 5,
  EFAULT = 14,
  EINVAL = 22
};
enum stop_kind { RUNNING, ENTRY, EXIT, SIGNAL, EXEC, TERMINATING, BREAKPOINT, STEP, CREATED };
constexpr uint64_t PSTATE_SS = 1ull << 21;

static bool permitted(const struct domain *parent, const struct domain *child) {
  return parent && !parent->zombie && !child->nondumpable && parent->user_ns == child->user_ns &&
         parent->euid == child->uid && parent->euid == child->euid && parent->euid == child->saved_uid &&
         parent->egid == child->gid && parent->egid == child->egid && parent->egid == child->saved_gid &&
         parent->caps == child->caps && parent->filter == child->filter;
}

static void report(struct thread *t, enum stop_kind kind) {
  struct trace_state *tr = &t->trace;
  unsigned sig = kind == SIGNAL ? SIGSTOP : SIGTRAP;
  if ((kind == ENTRY || kind == EXIT) && (tr->options & TRACESYSGOOD)) { sig |= 0x80; }
  // A tracer can change options while stopped. Keep the event that was
  // actually reported, especially for an initial, unmarked exec trap.
  if (kind != CREATED) {
    tr->event = kind == EXEC && (tr->options & TRACEEXEC) ? EVENT_EXEC : kind == TERMINATING ? EVENT_EXIT : 0;
  }
  sig |= tr->event << 8;
  tr->stop = kind;
  tr->status = (sig << 8) | 0x7f;
  cell_wake_child_waiters(tr->parent);
}

static void block_tracee(struct thread *t, enum stop_kind kind) {
  t->wait = (struct thread_wait){.reason = WAIT_TRACE, .target = t->trace.parent};
  t->running_cpu = -1;
  cell_mark_blocked(t);
  report(t, kind);
}

static void suspend(struct thread *t, struct trap_frame *f, enum stop_kind kind) {
  block_tracee(t, kind);
  cell_schedule(f);
}

int trace_spawn(struct thread *child, struct trap_frame *frame, enum trace_creation event) {
  struct thread *t = cell_current_thread_internal();
  if (!(t->trace.options & (1u << event))) { return 0; }
  struct domain *tracer = cell_find_domain(t->trace.parent);
  if (!permitted(tracer, child->domain)) { return 0; }
  if (!cell_trace_link(tracer, child)) { return -EAGAIN; }
  child->trace.options = t->trace.options;
  t->trace.event = event;
  t->trace.child_id = child->tid;
  t->trace.event_tid = pidns_local(pidns_active(tracer), child->tid);
  trap_set_result(frame, pidns_self_view(child->tid));

  // Publish the creation event before the child's initial SIGSTOP. Neither
  // task can execute user code until the tracer has resumed it.
  block_tracee(t, CREATED);
  block_tracee(child, SIGNAL);
  cell_schedule(frame);
  return CELL_SWITCHED;
}

// The vfork child may already have exec'd or exited by the time the tracer
// resumes its parent. Otherwise the parent must continue waiting for it.
static bool resume_vfork(struct thread *t) {
  if (t->trace.stop != CREATED || t->trace.event != TRACE_VFORK) { return false; }
  const struct domain *child = cell_find_domain(t->trace.child_id);
  if (!child || child->zombie || child->mm != t->domain->mm) { return false; }
  cell_clear_wait(t);
  t->wait = (struct thread_wait){.reason = WAIT_VFORK, .target = child->id};
  cell_mark_blocked(t);
  t->trace.stop = RUNNING;
  t->trace.status = 0;
  return true;
}

bool trace_trap(struct trap_frame *frame, bool step) {
  struct thread *t = cell_current_thread_internal();
  if (!t->trace.parent || (step && !t->trace.stepping)) { return false; }
  t->trace.stepping = false;
  frame->spsr_el1 &= ~PSTATE_SS;
  suspend(t, frame, step ? STEP : BREAKPOINT);
  return true;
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
  // A new thread or vfork child must never run with the parent's breakpoints.
  uint64_t nr = trap_syscall_number(f);
  if (nr == SYS_CLONE || nr == SYS_CLONE3) { vmm_restore_text(cell_domain_as(t->domain), 0, USER_VA_LIMIT); }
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
  block_tracee(t, EXIT);
}

void trace_forget(struct thread *t) {
  if (t->domain->mm) { vmm_restore_text(cell_domain_as(t->domain), 0, USER_VA_LIMIT); }
  t->tf.spsr_el1 &= ~PSTATE_SS;
  if (t->wait.reason == WAIT_TRACE && !resume_vfork(t)) {
    if (t->trace.stop == ENTRY || t->trace.stop == TERMINATING) { arch_restart_syscall(&t->tf); }
    cell_resume_wait(t);
    smp_notify();
  }
  cell_trace_unlink(t);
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

static int regset(struct thread *t, uint64_t type, uint64_t data, bool set) {
  struct {
    uint64_t base, len;
  } iov;
  if (type != 1 && (type != 2 || set)) { return -EINVAL; }
  if (!syscall_user_readable(data, sizeof(iov)) || !vmm_copy_from_user(syscall_active_as(), &iov, data, sizeof(iov))) {
    return -EFAULT;
  }
  if (type == 2) {
    struct {
      uint8_t q[32][16];
      uint32_t fpsr, fpcr, pad[2];
    } fp = {.fpsr = t->context.fp.fpsr, .fpcr = t->context.fp.fpcr};
    kmemcpy(fp.q, t->context.fp.q, sizeof(fp.q));
    if (iov.len > sizeof(fp)) { iov.len = sizeof(fp); }
    int rc = output(iov.base, &fp, iov.len);
    return rc ? rc : output(data, &iov, sizeof(iov));
  }
  uint64_t regs[34];
  kmemcpy(regs, &t->tf, sizeof(regs));
  if (t->trace.stop == ENTRY || t->trace.stop == EXIT) { regs[7] = t->trace.stop == EXIT; }
  if (iov.len > sizeof(regs)) { iov.len = sizeof(regs); }
  if (set) {
    // AArch64 hits BRK at the original PC. Accept a debugger's redundant
    // PC restore only if it leaves every register unchanged.
    uint64_t check[34];
    if (!syscall_user_readable(iov.base, iov.len) ||
        !vmm_copy_from_user(syscall_active_as(), check, iov.base, iov.len)) {
      return -EFAULT;
    }
    return kmemcmp(check, regs, iov.len) ? -EPERM : 0;
  }
  int rc = output(iov.base, regs, iov.len);
  return rc ? rc : output(data, &iov, sizeof(iov));
}

int64_t trace_request(uint64_t request, int pid, uint64_t addr, uint64_t data) {
  struct thread *self = cell_current_thread_internal();
  struct domain *d = self->domain;
  if (request == TRACEME) {
    const struct thread *parent = cell_find_thread(d->parent_id);
    if (!parent || parent->trace.parent || d->tracees || self->trace.parent || self->tid != d->id || d->refcount != 1 ||
        d->mm->refcount != 1 || !permitted(cell_find_domain(d->parent_id), d)) {
      return -EPERM;
    }
    return cell_trace_link(parent->domain, self) ? 0 : -EAGAIN;
  }
  if (request == SEIZE) { return -EIO; }
  struct thread *t = pid > 0 ? cell_find_thread(pidns_global(pidns_current(), pid)) : NULL;
  if (!t || t->trace.parent != d->id || t->state != THREAD_BLOCKED || t->wait.reason != WAIT_TRACE) { return -ESRCH; }
#ifdef __wasm__
  if (request == SINGLESTEP) { return -EIO; }
#endif
  if (request == CONT || request == SYSCALL || request == DETACH || request == SINGLESTEP) {
    if (data && data != SIGSTOP && data != SIGTRAP) { return -EINVAL; }
    if (request == DETACH || !permitted(d, t->domain)) {
      trace_forget(t);
      return 0;
    }
    if (request == SINGLESTEP) {
      if (t->trace.stop != BREAKPOINT) { return -EIO; }
      t->trace.stepping = true;
      t->tf.spsr_el1 |= PSTATE_SS;
    }
    t->trace.syscalls = request == SYSCALL;
    if (resume_vfork(t)) { return 0; }
    if (t->trace.syscalls && (t->trace.stop == CREATED || t->trace.event == EVENT_EXEC)) {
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
    bool completed = t->trace.stop == EXIT;
    t->trace.status = 0;
    t->trace.stop = RUNNING;
    cell_resume_wait(t);
    if (completed) { (void)cell_deliver_pending_signals(t); }
    smp_notify();
    return 0;
  }
  if (!permitted(d, t->domain)) { return -EPERM; }
  switch (request) {
  case OLDSETOPTIONS:
    // The legacy interface only sets syscall-stop marking.
    t->trace.options = data & TRACESYSGOOD;
    return 0;
  case SETOPTIONS:
    if (data & ~(uint64_t)(TRACESYSGOOD | TRACEFORK | TRACEVFORK | TRACECLONE | TRACEEXEC | TRACEEXIT)) {
      return -EINVAL;
    }
    t->trace.options = data;
    return 0;
  case GETEVENTMSG: {
    uint64_t msg = t->trace.event ? t->trace.event_tid : 0;
    if (t->trace.stop == TERMINATING) { msg = (t->tf.x[0] & 255) << 8; }
    return output(data, &msg, sizeof(msg));
  }
  case GETSIGINFO: {
    struct siginfo64 info = {.fields = {.si_signo = t->trace.stop == SIGNAL ? SIGSTOP : SIGTRAP, .si_code = 0}};
    if (t->trace.event) { info.fields.si_code = SIGTRAP | (t->trace.event << 8); }
    if (t->trace.stop == BREAKPOINT || t->trace.stop == STEP) {
      info.fields.si_code = t->trace.stop == STEP ? 2 : 1;
      info.fields.si_addr = t->tf.elr_el1;
    }
    return output(data, &info, sizeof(info));
  }
  case GET_SYSCALL_INFO:
    return syscall_info(t, addr, data);
  case GETREGSET:
  case SETREGSET:
    return regset(t, addr, data, request == SETREGSET);
#if defined(__aarch64__) && !__STDC_HOSTED__
  case POKETEXT: {
    if (t->domain->refcount != 1 || t->domain->mm->refcount != 1 || (addr & 3) ||
        !cell_domain_ensure_user_range(t->domain, addr, 4, VMM_ACCESS_EXEC)) {
      return -EIO;
    }
    // Some AArch64 ltrace builds supply the bytes for BRK in big-endian order.
    uint32_t insn = data;
    if (insn == 0x000020d4) { insn = 0xd4200000; }
    return vmm_text_breakpoint(cell_domain_as(t->domain), addr, insn) ? 0 : -EIO;
  }
#endif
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
