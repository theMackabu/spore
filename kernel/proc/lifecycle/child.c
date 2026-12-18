#include "abi/linux/shared/usage.h"
#include "arch/smp.h"
#include "mm/pool.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/memory.h"
#include "proc/pid_namespace.h"
#include "proc/process.h"
#include "proc/thread.h"
#include "proc/user_namespace.h"

enum {
  SIGCONT = 18,
  SIGCHLD = 17,
  SA_NOCLDSTOP = 1,
  CLD_STOPPED = 5,
  CLD_CONTINUED = 6,
  ECHILD = 10,
  EFAULT = 14,
  WNOHANG = 1,
  WSTOPPED = 2,
  WEXITED = 4,
  WCONTINUED = 8,
  WNOWAIT = 0x01000000,
  P_ALL = 0,
  P_PID = 1,
  P_PGID = 2,
  P_PIDFD = 3
};

static bool domain_has_running_thread(const struct domain *domain) {
  for (size_t i = 0, limit = cell_thread_slot_limit(); i < limit; ++i) {
    struct thread *thread = cell_thread_slot(i);
    if (thread != NULL && thread->domain == domain && thread->running_cpu >= 0) { return true; }
  }
  return false;
}

void cell_reap_namespace_orphan(struct domain *child) {
  if (child->used && child->zombie && !child->parent_id && pidns_active(child) &&
      child != cell_current_domain_internal() && !domain_has_running_thread(child)) {
    cell_destroy_domain(child);
  }
}

static bool matches(const struct domain *parent, const struct thread_wait *w, int tid, int pgrp) {
  int pid = w->target;
  if (w->child_group) { return pidns_local(pidns_active(parent), pgrp) == pid; }
  if (pid > 0) { return tid == pid; }
  if (pid == -1) { return true; }
  return pid ? pidns_local(pidns_active(parent), pgrp) == -(int64_t)pid : pgrp == parent->pgrp_id;
}

// The tracer can wait for a grandchild or individual thread. Reserve its
// final notification up front so the real parent can reap independently.
struct trace_target {
  struct trace_target *next;
  struct thread *task;
  int tid, pgrp, status;
  uint32_t uid;
  struct resource_usage usage;
};
static struct object_pool targets;

bool cell_trace_link(struct domain *tracer, struct thread *t) {
  int tid = pidns_local(pidns_active(tracer), t->tid);
  if (!tid || t->trace.parent || tracer == t->domain) { return false; }
  if (!targets.stride && !pool_init(&targets, sizeof(struct trace_target), MAX_THREADS)) { return false; }
  struct trace_target *target = pool_alloc(&targets);
  if (!target) { return false; }
  target->task = t;
  target->tid = tid;
  struct trace_target **link = &tracer->tracees;
  while (*link) {
    link = &(*link)->next;
  }
  *link = target;
  t->trace.parent = tracer->id;
  return true;
}

// A non-leader exec takes over the leader's PID. The exec message still
// identifies the old TID in the tracer's PID namespace.
void cell_trace_exec(struct thread *t) {
  if (!t->trace.parent) { return; }
  struct domain *tracer = cell_find_domain(t->trace.parent);
  if (!tracer) { return; }
  for (struct trace_target *target = tracer->tracees; target; target = target->next) {
    if (target->task != t) { continue; }
    t->trace.event_tid = target->tid;
    target->tid = pidns_local(pidns_active(tracer), t->domain->id);
    return;
  }
}

static void remove_target(struct trace_target **link) {
  struct trace_target *target = *link;
  *link = target->next;
  pool_free(&targets, target);
}

static void finish_trace(struct thread *t, int status, bool exiting) {
  if (!t->trace.parent) { return; }
  struct domain *tracer = cell_find_domain(t->trace.parent);
  t->trace = (struct trace_state){0};
  if (!tracer) { return; }
  for (struct trace_target **link = &tracer->tracees; *link; link = &(*link)->next) {
    struct trace_target *target = *link;
    if (target->task != t) { continue; }
    if (!exiting || (t->tid == t->domain->id && tracer->id == t->domain->parent_id)) {
      // Direct children already have a regular wait4 exit status.
      remove_target(link);
    } else {
      target->task = NULL;
      target->status = status;
      target->pgrp = t->domain->pgrp_id;
      target->uid = t->domain->uid;
      target->usage = cell_process_usage(t->domain);
      cell_wake_child_waiters(tracer->id);
    }
    return;
  }
}

void cell_trace_unlink(struct thread *t) {
  finish_trace(t, 0, false);
}

void cell_trace_exit(struct thread *t, int status) {
  finish_trace(t, status, true);
}

#ifndef SPORE_NATIVE_PORT
void cell_trace_detach_all(struct domain *tracer) {
  while (tracer->tracees) {
    struct thread *t = tracer->tracees->task;
    if (t) {
      trace_forget(t);
    } else {
      remove_target(&tracer->tracees);
    }
  }
}
#endif

static void notify_job(struct domain *child, int signal) {
  child->job_event = signal;
  struct domain *parent = cell_find_domain(child->parent_id);
  if (!parent || parent->zombie) return;
  cell_wake_child_waiters(parent->id);
  if (parent->signal_actions[SIGCHLD].flags & SA_NOCLDSTOP) return;
  struct siginfo_fields64 info = {
    .si_signo = SIGCHLD,
    .si_code = signal == SIGCONT ? CLD_CONTINUED : CLD_STOPPED,
    .sender = {pidns_local(pidns_active(parent), child->id), userns_visible(parent->user_ns, false, child->uid)},
    .child_status = signal};
  cell_signal_child_event(parent, info);
}

// Report the stop only after every CPU has given up its running thread.
void cell_complete_group_stop(struct domain *child) {
  if (!child->stop_signal || child->stop_complete || child->zombie || domain_has_running_thread(child)) return;
  child->stop_complete = true;
  notify_job(child, child->stop_signal);
}
void cell_continue_group(struct domain *child) {
  if (!child->stop_signal || child->zombie) return;
  child->stop_signal = 0;
  child->stop_complete = false;
  notify_job(child, SIGCONT);
  smp_notify();
}

static int write_wait_result(struct domain *parent, const struct thread_wait *w, int pid, uint32_t uid, int status,
                             const struct resource_usage *usage, int job) {
  uint64_t addr = w->child_status;
  struct siginfo64 info = {0};
  if (addr && w->child_waitid && pid) {
    bool trapped = (status & 255) == 0x7f;
    int signal = status & 127;
    info.fields = (struct siginfo_fields64){.si_signo = 17,
                                            .si_code = trapped  ? 4
                                                       : signal ? 2
                                                                : 1,
                                            .sender = {pid, userns_visible(parent->user_ns, false, uid)},
                                            .child_status = trapped || !signal ? status >> 8 : signal};
    if (job) {
      info.fields.si_code = job == SIGCONT ? CLD_CONTINUED : CLD_STOPPED;
      info.fields.child_status = job;
    }
    uint64_t times[] = {usage->user_us / 10000, usage->system_us / 10000};
    static_assert(sizeof(info.fields) == 32);
    __builtin_memcpy(info.pad, times, sizeof(times));
  }
  size_t size = w->child_waitid ? sizeof(info) : sizeof(status);
  const void *result = w->child_waitid ? (const void *)&info : (const void *)&status;
  if (addr && (!cell_domain_ensure_user_range(parent, addr, size, VMM_ACCESS_WRITE) ||
               !vmm_copy_to_user(cell_domain_as(parent), addr, result, size))) {
    return -EFAULT;
  }
  return w->child_usage && usage ? linux_write_rusage(parent, w->child_usage, usage) : 0;
}

static int reap(struct domain *parent, struct domain *child, const struct thread_wait *w) {
  int status = child->term_signal ? child->term_signal : (child->exit_status & 255) << 8;
  struct resource_usage usage = cell_process_usage(child);
  cell_merge_usage(&usage, &child->children_usage);
  int id = pidns_local(pidns_active(parent), child->id);
  if (write_wait_result(parent, w, id, child->uid, status, &usage, 0)) { return -EFAULT; }
  if (w->child_options & WNOWAIT) { return id; }
  cell_merge_usage(&parent->children_usage, &usage);
  cell_pidfd_reap(child);
  child->parent_id = 0;
  if (child != cell_current_domain_internal() && !domain_has_running_thread(child)) { cell_destroy_domain(child); }
  return id;
}

static int wait_result(struct domain *parent, const struct thread_wait *w) {
  int result = -ECHILD;
  for (struct trace_target **link = &parent->tracees; *link; link = &(*link)->next) {
    struct trace_target *target = *link;
    struct thread *t = target->task;
    int tid = target->tid;
    if (!matches(parent, w, tid, t ? t->domain->pgrp_id : target->pgrp)) { continue; }
    if (!t) {
      if (!(w->child_options & WEXITED)) { continue; }
      if (write_wait_result(parent, w, tid, target->uid, target->status, &target->usage, 0)) { return -EFAULT; }
      if (!(w->child_options & WNOWAIT)) { remove_target(link); }
      return tid;
    }
    if (t->trace.status) {
      // Only the real parent's final reap updates RUSAGE_CHILDREN.
      struct resource_usage usage = cell_process_usage(t->domain);
      if (write_wait_result(parent, w, tid, t->domain->uid, t->trace.status, &usage, 0)) { return -EFAULT; }
      if (!(w->child_options & WNOWAIT)) { t->trace.status = 0; }
      return tid;
    }
    result = 0;
  }
  for (size_t i = 0, limit = cell_domain_slot_limit(); i < limit; ++i) {
    struct domain *child = cell_domain_slot(i);
    if (!child->used || child->parent_id != parent->id ||
        !matches(parent, w, pidns_local(pidns_active(parent), child->id), child->pgrp_id)) {
      continue;
    }
    if (child->zombie && (w->child_options & WEXITED)) { return reap(parent, child, w); }
    // A fatal signal can take effect as soon as SIGCONT resumes the
    // child. Its continued event remains observable until final reap.
    int event = child->job_event;
    if (child->zombie && event != SIGCONT) continue;
    if (event && (w->child_options & (event == SIGCONT ? WCONTINUED : WSTOPPED))) {
      int id = pidns_local(pidns_active(parent), child->id);
      struct resource_usage usage = cell_process_usage(child);
      int status = event == SIGCONT ? 0xffff : (event << 8) | 0x7f;
      if (write_wait_result(parent, w, id, child->uid, status, &usage, event)) return -EFAULT;
      if (!(w->child_options & WNOWAIT)) child->job_event = 0;
      return id;
    }
    if (!child->zombie) result = 0;
  }
  return result;
}

void cell_wake_child_waiters(int parent_id) {
  size_t cursor = 0;
  struct thread *thread;
  while ((thread = cell_next_waiter(WAIT_CHILD, &cursor))) {
    if (thread->domain->id != parent_id || thread->wait.child_servicing) { continue; }
    thread->wait.child_servicing = true;
    int result = wait_result(thread->domain, &thread->wait);
    thread->wait.child_servicing = false;
    if (result) {
      cell_finish_wait(thread, result > 0 && thread->wait.child_waitid ? 0 : result);
      smp_notify();
    }
  }
}

void cell_wake_parent_of(struct domain *child) {
  if (child->zombie) { cell_pidfd_exit(child); }
  cell_wake_vfork_parent_of(child->id);
  if (!child->parent_id) {
    cell_reap_namespace_orphan(child);
    return;
  }
  int parent_id = child->parent_id;
  int signal = child->exit_signal;
  struct domain *parent = cell_find_domain(parent_id);
  struct siginfo_fields64 info = {.si_signo = signal,
                                  .si_code = child->term_signal ? 2 : 1,
                                  .sender = {pidns_local(pidns_active(parent), child->id), child->uid},
                                  .child_status = child->term_signal ? child->term_signal : child->exit_status & 255};
  cell_wake_child_waiters(parent_id);
  if (signal && parent && !parent->zombie) {
    info.sender.uid = userns_visible(parent->user_ns, false, info.sender.uid);
    if (signal == 17) {
      cell_signal_child_event(parent, info);
    } else {
      cell_signal_domain(parent, signal, NULL);
    }
  }
}

int cell_wait4_options(int pid, uint64_t status_addr, int options, uint64_t usage_addr, struct trap_frame *frame) {
  struct domain *parent = cell_current_domain_internal();
  if (!parent) { return -ECHILD; }
  struct thread_wait w = {.reason = WAIT_CHILD,
                          .target = pid,
                          .child_status = status_addr,
                          .child_usage = usage_addr,
                          .child_options = WEXITED | (options & (WSTOPPED | WCONTINUED))};
  int result = wait_result(parent, &w);
  if (result || (options & WNOHANG)) { return result; }
  return cell_block_current(frame, w);
}

int cell_waitid(int which, int id, uint64_t info, unsigned options, uint64_t usage, struct trap_frame *frame) {
  if (!(options & (WEXITED | WSTOPPED | WCONTINUED)) ||
      (options & ~(unsigned)(WEXITED | WSTOPPED | WCONTINUED | WNOHANG | WNOWAIT | 0xe0000000u))) {
    return -22;
  }
  struct domain *parent = cell_current_domain_internal();
  struct thread_wait w = {.reason = WAIT_CHILD,
                          .child_status = info,
                          .child_usage = usage,
                          .child_options = options,
                          .child_waitid = true,
                          .target = id};
  bool nonblock = false;
  switch (which) {
  case P_ALL:
    w.target = -1;
    break;
  case P_PID:
    if (id <= 0) { return -22; }
    break;
  case P_PGID:
    if (id < 0) { return -22; }
    w.child_group = true;
    if (!id) { w.target = pidns_self_view(parent->pgrp_id); }
    break;
  case P_PIDFD: {
    struct open_file *file = cell_fd_file(id);
    if (!file || file->type != OPEN_PIDFD) { return -9; }
    w.target = pidns_self_view(file->pidfd.id);
    if (!w.target) { return -ECHILD; }
    nonblock = (file->flags & 04000) != 0;
    break;
  }
  default:
    return -22;
  }
  int result = wait_result(parent, &w);
  if (result) { return result < 0 ? result : 0; }
  if (options & WNOHANG) { return write_wait_result(parent, &w, 0, 0, 0, NULL, 0); }
  if (nonblock) { return -11; }
  return cell_block_current(frame, w);
}

bool cell_trace_permitted(const struct domain *parent, const struct domain *child) {
  return parent && !parent->zombie && !child->nondumpable && parent->user_ns == child->user_ns &&
         parent->euid == child->uid && parent->euid == child->euid && parent->euid == child->saved_uid &&
         parent->egid == child->gid && parent->egid == child->egid && parent->egid == child->saved_gid &&
         parent->landlock == child->landlock && parent->caps == child->caps && parent->filter == child->filter;
}
