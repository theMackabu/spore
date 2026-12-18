#include "abi/linux/shared/signal.h"
#include "abi/linux/shared/time/ticks.h"
#include "abi/linux/shared/usercopy.h"
#include "arch/regs.h"
#include "handlers.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/memory.h"
#include "proc/pid_namespace.h"
#include "proc/poll.h"
#include "proc/signal.h"
#include "proc/thread.h"

#include <stdint.h>

enum {
  ENOMEM = 12,
  EFAULT = 14,
  EINVAL = 22,
  EPERM = 1,
  SIG_BLOCK = 0,
  SIG_UNBLOCK = 1,
  SIG_SETMASK = 2,
  SIGKILL = 9,
  SIGSTOP = 19,
  SS_ONSTACK = 1,
  SS_DISABLE = 2,
  MINSIGSTKSZ = 2048,
  NSIG = 65,
};

struct k_sigaction64 {
  uint64_t handler;
  uint64_t flags;
#ifndef __riscv
  uint64_t restorer;
#endif
  uint32_t mask[2];
};

static bool on_sigaltstack(const struct thread *thread, const struct trap_frame *frame) {
  if (thread == NULL || frame == NULL || (thread->sigaltstack_flags & SS_DISABLE) != 0 ||
      thread->sigaltstack_size == 0) {
    return false;
  }
  uint64_t end = thread->sigaltstack_sp + thread->sigaltstack_size;
  return end >= thread->sigaltstack_sp && trap_user_stack(frame) >= thread->sigaltstack_sp &&
         trap_user_stack(frame) < end;
}

int64_t sys_sigaltstack(struct trap_frame *frame, uint64_t new_addr, uint64_t old_addr) {
  struct thread *thread = cell_current_thread_internal();
  if (thread == NULL) { return -(int64_t)EFAULT; }
  bool onstack = on_sigaltstack(thread, frame);
  if (old_addr != 0) {
    struct stack_t64 old = {
      .ss_sp = thread->sigaltstack_sp,
      .ss_flags = onstack ? SS_ONSTACK : thread->sigaltstack_flags,
      .ss_size = thread->sigaltstack_size,
    };
    if (!syscall_user_writable(old_addr, sizeof(old)) ||
        !vmm_copy_to_user(syscall_active_as(), old_addr, &old, sizeof(old))) {
      return -(int64_t)EFAULT;
    }
  }
  if (new_addr != 0) {
    if (onstack) { return -(int64_t)EPERM; }
    struct stack_t64 next;
    if (!syscall_user_readable(new_addr, sizeof(next)) ||
        !vmm_copy_from_user(syscall_active_as(), &next, new_addr, sizeof(next))) {
      return -(int64_t)EFAULT;
    }
    if ((next.ss_flags & ~(uint32_t)SS_DISABLE) != 0) { return -(int64_t)EINVAL; }
    if ((next.ss_flags & SS_DISABLE) == 0 && next.ss_size < MINSIGSTKSZ) { return -(int64_t)ENOMEM; }
    thread->sigaltstack_sp = (next.ss_flags & SS_DISABLE) != 0 ? 0 : next.ss_sp;
    thread->sigaltstack_size = (next.ss_flags & SS_DISABLE) != 0 ? 0 : next.ss_size;
    thread->sigaltstack_flags = (next.ss_flags & SS_DISABLE) != 0 ? SS_DISABLE : 0;
  }
  return 0;
}

int sys_rt_sigpending(uint64_t addr, uint64_t size) {
  if (size > sizeof(uint64_t)) return -EINVAL;
  struct thread *t = cell_current_thread_internal();
  uint64_t pending = (t->pending_signals | t->domain->pending_signals) & t->signal_mask;
  return syscall_user_writable(addr, size) && vmm_copy_to_user(syscall_active_as(), addr, &pending, size) ? 0 : -EFAULT;
}

int64_t sys_rt_sigtimedwait(struct trap_frame *frame, uint64_t set, uint64_t info, uint64_t timeout, uint64_t size) {
  uint64_t mask;
  if (size != sizeof(mask)) { return -EINVAL; }
  if (!syscall_user_readable(set, size) || !vmm_copy_from_user(syscall_active_as(), &mask, set, size)) {
    return -EFAULT;
  }
  mask &= ~((1ull << (SIGKILL - 1)) | (1ull << (SIGSTOP - 1)));
  struct thread_wait wait = {.reason = WAIT_SIGWAIT, .sigwait_set = mask, .sigwait_info = info};
  bool nonblock = false;
  if (timeout) {
    struct timespec64 ts;
    if (!syscall_user_readable(timeout, sizeof(ts)) ||
        !vmm_copy_from_user(syscall_active_as(), &ts, timeout, sizeof(ts))) {
      return -EFAULT;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) { return -EINVAL; }
    nonblock = ts.tv_sec == 0 && ts.tv_nsec == 0;
    uint64_t now = cell_uptime_ticks();
    wait.has_deadline = true;
    wait.deadline_tick =
      (uint64_t)ts.tv_sec >= (UINT64_MAX - now) / 100 ? UINT64_MAX : now + timespec_to_scheduler_ticks(&ts);
  }
  int rc = cell_take_waited_signal(cell_current_thread_internal(), mask, info);
  return rc != -11 || nonblock ? rc : cell_block_current(frame, wait);
}

int64_t sys_rt_sigsuspend(struct trap_frame *frame, uint64_t set, uint64_t size) {
  uint64_t mask;
  if (size != sizeof(mask)) { return -EINVAL; }
  if (!syscall_user_readable(set, size) || !vmm_copy_from_user(syscall_active_as(), &mask, set, size)) {
    return -EFAULT;
  }
  return cell_ppoll_current(0, 0, false, 0, &mask, frame);
}

int64_t sys_rt_sigprocmask(struct trap_frame *frame, uint64_t how, uint64_t set, uint64_t oldset, uint64_t sigsetsize) {
  if (sigsetsize != sizeof(uint64_t)) { return -(int64_t)EINVAL; }
  if (set != 0 && how != SIG_BLOCK && how != SIG_UNBLOCK && how != SIG_SETMASK) { return -(int64_t)EINVAL; }
  uint64_t next = 0;
  if (set != 0) {
    if (!syscall_user_readable(set, sizeof(uint64_t)) ||
        !vmm_copy_from_user(syscall_active_as(), &next, set, sizeof(next))) {
      return -(int64_t)EFAULT;
    }
  }
  struct thread *thread = cell_current_thread_internal();
  uint64_t old = thread == NULL ? 0 : thread->signal_mask;
  if (oldset != 0) {
    if (!syscall_user_writable(oldset, sizeof(old)) ||
        !vmm_copy_to_user(syscall_active_as(), oldset, &old, sizeof(old))) {
      return -(int64_t)EFAULT;
    }
  }
  if (thread != NULL && set != 0) {
    uint64_t mask = thread->signal_mask;
    if (how == SIG_BLOCK) mask |= next;
    else if (how == SIG_UNBLOCK) mask &= ~next;
    else mask = next;
    thread->signal_mask = cell_sanitize_signal_mask(mask);
    // Under PTRACE_SYSCALL, expose the mask change's return value before
    // replacing the saved registers with the pending handler's arguments.
    if (!thread->trace.syscalls && (thread->pending_signals | thread->domain->pending_signals) != 0 && frame != NULL) {
      trap_set_result(frame, 0);
      if (cell_deliver_pending_signals_current(frame)) { return CELL_SWITCHED; }
    }
  }
  return 0;
}

int cell_rt_sigaction(int signal, uint64_t act_addr, uint64_t old_addr, uint64_t sigset_size) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL || signal <= 0 || signal >= NSIG || sigset_size != 8) { return -EINVAL; }
  if (act_addr && (signal == SIGKILL || signal == SIGSTOP)) return -EINVAL;
  if (old_addr != 0) {
    struct k_sigaction64 old = {
      .handler = domain->signal_actions[signal].handler,
      .flags = domain->signal_actions[signal].flags,
#ifndef __riscv
      .restorer = domain->signal_actions[signal].restorer,
#endif
    };
    old.mask[0] = (uint32_t)(domain->signal_actions[signal].mask & 0xffffffffu);
    old.mask[1] = (uint32_t)(domain->signal_actions[signal].mask >> 32);
    if (!cell_domain_ensure_user_range(domain, old_addr, sizeof(old), VMM_ACCESS_WRITE) ||
        !vmm_copy_to_user(cell_domain_as(domain), old_addr, &old, sizeof(old))) {
      return -EFAULT;
    }
  }
  if (act_addr != 0) {
    struct k_sigaction64 act;
    if (!cell_domain_ensure_user_range(domain, act_addr, sizeof(act), VMM_ACCESS_READ) ||
        !vmm_copy_from_user(cell_domain_as(domain), &act, act_addr, sizeof(act))) {
      return -EFAULT;
    }
    domain->signal_actions[signal].handler = act.handler;
    domain->signal_actions[signal].flags = act.flags;
#ifndef __riscv
    domain->signal_actions[signal].restorer = act.restorer;
#endif
    domain->signal_actions[signal].mask = ((uint64_t)act.mask[1] << 32) | act.mask[0];
  }
  return 0;
}

static int read_queued_info(uint64_t addr, int sig, bool require_match, struct siginfo_fields64 *out) {
  struct siginfo64 info;
  if (!syscall_user_readable(addr, sizeof(info)) ||
      !vmm_copy_from_user(syscall_active_as(), &info, addr, sizeof(info))) {
    return -EFAULT;
  }
  if (require_match && info.fields.si_signo != sig) { return -EINVAL; }
  if (info.fields.si_code >= 0 || info.fields.si_code == -6 || info.fields.si_code == -2) { return -EPERM; }
  *out = info.fields;
  out->si_signo = sig;
  return 0;
}

int sys_sigqueueinfo(int pid, int tid, int signal, uint64_t addr) {
  if (pid <= 0 || (unsigned)signal >= NSIG) { return -EINVAL; }
  struct siginfo_fields64 info;
  int rc = read_queued_info(addr, signal, false, &info);
  if (rc) { return rc; }
  struct domain *victim = cell_find_domain(pidns_global(pidns_current(), pid));
  struct thread *t = tid ? cell_find_thread(pidns_global(pidns_current(), tid)) : NULL;
  if (tid && !t) { return -3; }
  return cell_send_queued(victim, t, info);
}

int sys_pidfd_send_signal(int fd, int sig, uint64_t addr, unsigned flags) {
  enum { THREAD = 1, THREAD_GROUP = 2, PROCESS_GROUP = 4 };
  if ((unsigned)sig >= NSIG || (flags && flags != THREAD && flags != THREAD_GROUP && flags != PROCESS_GROUP)) {
    return -EINVAL;
  }
  struct open_file *file = cell_fd_file(fd);
  if (!file || file->type != OPEN_PIDFD) { return -9; }
  int id = file->pidfd.id;
  if (!id) { return -3; }
  if (!pidns_self_view(id)) { return -EINVAL; }
  struct thread *t = cell_find_thread(id);
  struct domain *d = file->pidfd.thread ? (t ? t->domain : NULL) : cell_find_domain(id);
  if (!d) { return -3; }
  struct siginfo_fields64 info = {.si_signo = sig};
  if (addr) {
    int rc = read_queued_info(addr, sig, true, &info);
    if (rc) { return rc; }
  }
  if (flags == PROCESS_GROUP) {
    if (d->pgrp_id != id) { return -3; }
    int result = -3;
    for (size_t i = 0; i < cell_domain_slot_limit(); ++i) {
      struct domain *member = cell_domain_slot(i);
      if (!member->used || member->pgrp_id != id || !pidns_self_view(member->id)) { continue; }
      int rc = cell_send_queued(member, NULL, info);
      if (result) { result = rc; }
    }
    return result;
  }
  bool specific = flags == THREAD || (!flags && file->pidfd.thread);
  if (specific && !t) { return -3; }
  return cell_send_queued(d, specific ? t : NULL, info);
}
