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

enum { ECHILD = 10, EFAULT = 14, WNOHANG = 1 };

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

static bool matches(const struct domain *parent, int pid, int tid, int pgrp) {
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

static int write_wait_result(struct domain *parent, uint64_t status_addr, uint64_t usage_addr, int status,
                             const struct resource_usage *usage) {
  if (status_addr && (!cell_domain_ensure_user_range(parent, status_addr, sizeof(status), VMM_ACCESS_WRITE) ||
                      !vmm_copy_to_user(cell_domain_as(parent), status_addr, &status, sizeof(status)))) {
    return -EFAULT;
  }
  return usage_addr ? linux_write_rusage(parent, usage_addr, usage) : 0;
}

static int reap(struct domain *parent, struct domain *child, uint64_t status_addr, uint64_t usage_addr) {
  int status = child->term_signal ? child->term_signal : (child->exit_status & 255) << 8;
  struct resource_usage usage = cell_process_usage(child);
  cell_merge_usage(&usage, &child->children_usage);
  if (write_wait_result(parent, status_addr, usage_addr, status, &usage)) { return -EFAULT; }
  cell_merge_usage(&parent->children_usage, &usage);
  int id = pidns_local(pidns_active(parent), child->id);
  cell_pidfd_reap(child);
  child->parent_id = 0;
  if (child != cell_current_domain_internal() && !domain_has_running_thread(child)) { cell_destroy_domain(child); }
  return id;
}

static int wait_result(struct domain *parent, int pid, uint64_t status_addr, uint64_t usage_addr) {
  int result = -ECHILD;
  for (struct trace_target **link = &parent->tracees; *link; link = &(*link)->next) {
    struct trace_target *target = *link;
    struct thread *t = target->task;
    int tid = target->tid;
    if (!matches(parent, pid, tid, t ? t->domain->pgrp_id : target->pgrp)) { continue; }
    if (!t) {
      if (write_wait_result(parent, status_addr, usage_addr, target->status, &target->usage)) { return -EFAULT; }
      remove_target(link);
      return tid;
    }
    if (t->trace.status) {
      // Only the real parent's final reap updates RUSAGE_CHILDREN.
      struct resource_usage usage = cell_process_usage(t->domain);
      if (write_wait_result(parent, status_addr, usage_addr, t->trace.status, &usage)) { return -EFAULT; }
      t->trace.status = 0;
      return tid;
    }
    result = 0;
  }
  for (size_t i = 0, limit = cell_domain_slot_limit(); i < limit; ++i) {
    struct domain *child = cell_domain_slot(i);
    if (!child->used || child->parent_id != parent->id ||
        !matches(parent, pid, pidns_local(pidns_active(parent), child->id), child->pgrp_id)) {
      continue;
    }
    if (child->zombie) { return reap(parent, child, status_addr, usage_addr); }
    result = 0;
  }
  return result;
}

void cell_wake_child_waiters(int parent_id) {
  size_t cursor = 0;
  struct thread *thread;
  while ((thread = cell_next_waiter(WAIT_CHILD, &cursor))) {
    if (thread->domain->id != parent_id || thread->wait.child_servicing) { continue; }
    thread->wait.child_servicing = true;
    int result = wait_result(thread->domain, thread->wait.target, thread->wait.child_status, thread->wait.child_usage);
    thread->wait.child_servicing = false;
    if (result) {
      cell_finish_wait(thread, result);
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
      cell_signal_child_exit(parent, info);
    } else {
      cell_signal_domain(parent, signal, NULL);
    }
  }
}

int cell_wait4_options(int pid, uint64_t status_addr, int options, uint64_t usage_addr, struct trap_frame *frame) {
  struct domain *parent = cell_current_domain_internal();
  if (!parent) { return -ECHILD; }
  int result = wait_result(parent, pid, status_addr, usage_addr);
  if (result || (options & WNOHANG)) { return result; }
  return cell_block_current(
    frame,
    (struct thread_wait){.reason = WAIT_CHILD, .target = pid, .child_status = status_addr, .child_usage = usage_addr});
}
