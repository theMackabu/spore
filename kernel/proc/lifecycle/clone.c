#include "arch/smp.h"
#include "fs/mount_namespace.h"
#include "lib/kstr.h"
#include "net/namespace.h"
#include "proc/domain.h"
#include "proc/fd.h"
#include "proc/ipc_namespace.h"
#include "proc/memory.h"
#include "proc/pid_namespace.h"
#include "proc/process.h"
#include "proc/thread.h"
#include "proc/user_namespace.h"
#include "proc/uts.h"

enum {
  EAGAIN = 11,
  EFAULT = 14,
  ENOMEM = 12,
  CLONE_SETTLS = 0x00080000,
  CLONE_PARENT_SETTID = 0x00100000,
  CLONE_CHILD_CLEARTID = 0x00200000,
  CLONE_CHILD_SETTID = 0x01000000,
};

// Install a requested pidfd after copying the descriptor table, but
// before either the child or a tracer can observe successful creation.
static int publish_child(struct thread *child, struct trap_frame *frame, enum trace_creation event, uint64_t flags,
                         uint64_t pidfd_out) {
  int rc = 0;
  int fd = -1;
  if (flags & CLONE_CLEAR_SIGHAND) {
    for (size_t i = 1; i < 65; ++i) {
      struct signal_action *action = &child->domain->signal_actions[i];
      if (action->handler != 1) { *action = (struct signal_action){0}; }
    }
  }
  if (flags & CLONE_PIDFD) {
    fd = cell_pidfd_open(pidns_self_view(child->tid), child->tid == child->domain->id ? 0 : 0200);
    if (fd < 0) {
      rc = fd;
    } else if (!vmm_copy_to_user(cell_current_as(), pidfd_out, &fd, sizeof(fd))) {
      rc = -EFAULT;
    }
  }
#ifndef SPORE_NATIVE_PORT
  if (!rc && cell_current_thread_internal()->trace.parent) { rc = trace_spawn(child, frame, event); }
#else
  (void)frame;
  (void)event;
#endif
  if (rc < 0 && rc != CELL_SWITCHED) {
    if (fd >= 0) { cell_fd_close(fd); }
    if (child->tid == child->domain->id) {
      cell_destroy_domain(child->domain);
    } else {
      cell_release_thread(child);
    }
  }
  return rc;
}

static void inherit_fork_context(struct thread *child, const struct thread *parent) {
  child->state = THREAD_RUNNABLE;
  child->tf = parent->tf;
  child->context = parent->context;
  child->signal_mask = parent->signal_mask;
  child->pending_signals = 0;
  child->sigaltstack_sp = parent->sigaltstack_sp;
  child->sigaltstack_size = parent->sigaltstack_size;
  child->sigaltstack_flags = parent->sigaltstack_flags;
  trap_set_result(&child->tf, 0);
}

int cell_fork_current(struct trap_frame *frame, uint64_t flags, uint64_t newsp, uint64_t parent_tid, uint64_t child_tid,
                      uint64_t pidfd_out) {
  struct domain *parent = cell_current_domain_internal();
  if (parent == NULL || parent->mm == NULL) { return -ENOMEM; }
  struct thread *child_thread = cell_alloc_process();
  if (child_thread == NULL) { return -EAGAIN; }
  struct domain *child_domain = child_thread->domain;
  cell_save_current(frame);
  struct process_mm *child_mm = cell_mm_clone_cow(parent->mm);
  if (child_mm == NULL || !cell_domain_set_mm(child_domain, child_mm)) {
    if (child_mm != NULL) { cell_mm_release(child_mm); }
    cell_destroy_domain(child_domain);
    return -ENOMEM;
  }
  cell_copy_domain_metadata(child_domain, parent);
  int ns_rc = cell_unshare_namespaces(
    child_thread, flags & (CLONE_NEWUSER | CLONE_NEWUTS | CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWNET | CLONE_NEWPID));
  if (ns_rc) {
    cell_destroy_domain(child_domain);
    return ns_rc;
  }
  ns_rc = pidns_allocate(child_domain->child_pid_ns, child_domain->id, &child_domain->pid_entry);
  if (ns_rc) {
    cell_destroy_domain(child_domain);
    return ns_rc;
  }
  if (!cell_copy_fd_table(child_domain, parent)) {
    cell_destroy_domain(child_domain);
    return -12;
  }
  if (flags & CLONE_PARENT) {
    child_domain->parent_id = parent->parent_id;
    child_domain->parent_tid = parent->parent_tid;
    child_domain->exit_signal = parent->exit_signal;
  } else {
    child_domain->parent_id = parent->id;
    child_domain->exit_signal = flags & 0xff;
  }
  inherit_fork_context(child_thread, cell_current_thread_internal());
  child_thread->rseq_addr = cell_current_thread_internal()->rseq_addr;
  child_thread->rseq_signature = cell_current_thread_internal()->rseq_signature;
  child_thread->rseq_cpu = cell_current_thread_internal()->rseq_cpu;
  if (newsp) { trap_set_stack(&child_thread->tf, newsp); }
  if (flags & CLONE_CHILD_CLEARTID) { child_thread->clear_child_tid = child_tid; }
  if (flags & CLONE_CHILD_SETTID) {
    uint32_t tid = pidns_local(pidns_active(child_domain), child_thread->tid);
    if (!vmm_copy_to_user(cell_domain_as(child_domain), child_tid, &tid, sizeof(tid))) {
      cell_destroy_domain(child_domain);
      return -EFAULT;
    }
  }
  if (flags & CLONE_PARENT_SETTID) {
    int tid = pidns_self_view(child_domain->id);
    if (!cell_domain_ensure_user_range(parent, parent_tid, sizeof(tid), VMM_ACCESS_WRITE) ||
        !vmm_copy_to_user(cell_domain_as(parent), parent_tid, &tid, sizeof(tid))) {
      cell_destroy_domain(child_domain);
      return -EFAULT;
    }
  }
  trap_set_result(&cell_current_thread_internal()->tf, (uint64_t)pidns_self_view(child_domain->id));
  copy_cstr(child_domain->name, sizeof(child_domain->name), cell_current_name());
  int traced = publish_child(child_thread, frame, (flags & 255) == 17 ? TRACE_FORK : TRACE_CLONE, flags, pidfd_out);
  if (traced) { return traced; }
  smp_notify();
  return pidns_self_view(child_domain->id);
}

int cell_vfork_current(struct trap_frame *frame, uint64_t newsp, uint64_t flags, uint64_t parent_tid, uint64_t tls,
                       uint64_t child_tid, uint64_t pidfd_out) {
  struct domain *parent = cell_current_domain_internal();
  if (parent == NULL || parent->mm == NULL) { return -ENOMEM; }
  struct thread *child_thread = cell_alloc_process();
  if (child_thread == NULL) { return -EAGAIN; }
  struct domain *child = child_thread->domain;
  cell_save_current(frame);
  if (!cell_domain_set_mm(child, cell_mm_retain(parent->mm))) {
    cell_destroy_domain(child);
    return -ENOMEM;
  }
  cell_copy_domain_metadata(child, parent);
  int rc = pidns_allocate(child->child_pid_ns, child->id, &child->pid_entry);
  if (rc) {
    cell_destroy_domain(child);
    return rc;
  }
  if (!cell_copy_fd_table(child, parent)) {
    cell_destroy_domain(child);
    return -12;
  }
  child->parent_id = parent->id;
  child->exit_signal = flags & 0xff;
  inherit_fork_context(child_thread, cell_current_thread_internal());
  if (newsp != 0) { trap_set_stack(&child_thread->tf, newsp); }
  if ((flags & CLONE_SETTLS) != 0) {
    child_thread->context.thread_pointer = tls;
#ifdef __riscv
    child_thread->tf.tp = tls;
#endif
  }
  child_thread->clear_child_tid = ((flags & CLONE_CHILD_CLEARTID) != 0) ? child_tid : 0;
  if ((flags & CLONE_PARENT_SETTID) != 0 && parent_tid != 0) {
    uint32_t pid = pidns_self_view(child->id);
    struct user_address_space *as = cell_domain_as(parent);
    if (as == NULL || !vmm_copy_to_user(as, parent_tid, &pid, sizeof(pid))) {
      cell_release_thread(child_thread);
      cell_destroy_domain(child);
      return -EFAULT;
    }
  }
  if ((flags & CLONE_CHILD_SETTID) != 0 && child_tid != 0) {
    uint32_t pid = pidns_local(pidns_active(child), child->id);
    struct user_address_space *as = cell_domain_as(child);
    if (as == NULL || !vmm_copy_to_user(as, child_tid, &pid, sizeof(pid))) {
      cell_release_thread(child_thread);
      cell_destroy_domain(child);
      return -EFAULT;
    }
  }
  trap_set_result(&cell_current_thread_internal()->tf, (uint64_t)pidns_self_view(child->id));
  trap_set_result(frame, (uint64_t)pidns_self_view(child->id));
  copy_cstr(child->name, sizeof(child->name), cell_current_name());
  int traced = publish_child(child_thread, frame, TRACE_VFORK, flags, pidfd_out);
  if (traced) { return traced; }
  cell_current_thread_internal()->running_cpu = -1;
  cell_current_thread_internal()->wait.reason = WAIT_VFORK;
  cell_current_thread_internal()->wait.target = child->id;
  cell_mark_blocked(cell_current_thread_internal());
  smp_notify();
  cell_schedule(frame);
  return CELL_SWITCHED;
}

int cell_clone_thread_current(struct trap_frame *frame, uint64_t flags, uint64_t newsp, uint64_t parent_tid,
                              uint64_t tls, uint64_t child_tid, uint64_t pidfd_out) {
  struct domain *domain = cell_current_domain_internal();
  if (domain == NULL || cell_current_thread_internal() == NULL || newsp == 0) { return -22; }
  struct thread *thread = cell_alloc_thread(domain, false);
  if (thread == NULL) { return -EAGAIN; }
  cell_save_current(frame);
  thread->state = THREAD_RUNNABLE;
  copy_cstr(thread->comm, sizeof(thread->comm), cell_current_name());
  thread->tf = cell_current_thread_internal()->tf;
  thread->context = cell_current_thread_internal()->context;
  thread->signal_mask = cell_current_thread_internal()->signal_mask;
  thread->pending_signals = 0;
  thread->sigaltstack_flags = 2;
  trap_set_result(&thread->tf, 0);
  trap_set_stack(&thread->tf, newsp);
  if ((flags & CLONE_SETTLS) != 0) {
    thread->context.thread_pointer = tls;
#ifdef __riscv
    thread->tf.tp = tls;
#endif
  }
  thread->clear_child_tid = ((flags & CLONE_CHILD_CLEARTID) != 0) ? child_tid : 0;
  if ((flags & CLONE_PARENT_SETTID) != 0 && parent_tid != 0) {
    uint32_t tid = pidns_self_view(thread->tid);
    struct user_address_space *as = cell_domain_as(domain);
    if (as != NULL) { (void)vmm_copy_to_user(as, parent_tid, &tid, sizeof(tid)); }
  }
  if ((flags & CLONE_CHILD_SETTID) != 0 && child_tid != 0) {
    uint32_t tid = pidns_self_view(thread->tid);
    struct user_address_space *as = cell_domain_as(domain);
    if (as != NULL) { (void)vmm_copy_to_user(as, child_tid, &tid, sizeof(tid)); }
  }
  trap_set_result(&cell_current_thread_internal()->tf, (uint64_t)pidns_self_view(thread->tid));
  int traced = publish_child(thread, frame, TRACE_CLONE, flags, pidfd_out);
  if (traced) { return traced; }
  smp_notify();
  return pidns_self_view(thread->tid);
}

int cell_set_tid_address_current(uint64_t clear_child_tid) {
  if (cell_current_thread_internal() == NULL) { return 0; }
  cell_current_thread_internal()->clear_child_tid = clear_child_tid;
  return pidns_self_view(cell_current_tid());
}
