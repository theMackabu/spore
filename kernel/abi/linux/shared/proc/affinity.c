#include "abi/linux/shared/usercopy.h"
#include "arch/smp.h"
#include "handlers.h"
#include "proc/domain.h"
#include "proc/pid_namespace.h"
#include "proc/thread.h"
#include "proc/user_namespace.h"

enum { EINVAL = 22, EFAULT = 14, ESRCH = 3, EPERM = 1 };
static_assert(SPORE_BOOT_CPU_MAX <= 64);

static struct thread *lookup(int tid) {
  return !tid ? cell_current_thread_internal() : cell_find_thread(pidns_global(pidns_current(), tid));
}

int64_t sys_sched_getaffinity(int tid, uint64_t mask, uint64_t len) {
  if (tid < 0 || len < 8 || len % 8) { return -EINVAL; }
  struct thread *t = lookup(tid);
  if (!t) { return -ESRCH; }
  uint64_t out = t->affinity & cell_online_cpus();
  return syscall_user_writable(mask, sizeof(out)) && vmm_copy_to_user(syscall_active_as(), mask, &out, sizeof(out))
           ? 8
           : -EFAULT;
}

int64_t sys_sched_setaffinity(struct trap_frame *frame, int tid, uint64_t mask, uint64_t len) {
  if (tid < 0 || !len) { return -EINVAL; }
  struct thread *t = lookup(tid);
  if (!t) { return -ESRCH; }
  const struct domain *self = cell_current_domain_internal();
  if (self->euid != t->domain->uid && self->euid != t->domain->euid &&
      !cell_ns_capable(t->domain->user_ns, CAP_SYS_NICE)) {
    return -EPERM;
  }
  uint64_t cpus = 0;
  if (len > sizeof(cpus)) { len = sizeof(cpus); }
  if (!syscall_user_readable(mask, len) || !vmm_copy_from_user(syscall_active_as(), &cpus, mask, len)) {
    return -EFAULT;
  }
  cpus &= cell_online_cpus();
  if (!cpus) { return -EINVAL; }
  t->affinity = cpus;
  smp_notify();
  if (t == cell_current_thread_internal() && !(cpus & (1ull << smp_current_cpu())) && !t->trace.syscalls) {
    trap_set_result(frame, 0);
    cell_schedule(frame);
    return CELL_SWITCHED;
  }
  return 0;
}

int64_t sys_getcpu(uint64_t cpu_addr, uint64_t node_addr) {
  uint32_t cpu = smp_current_cpu(), node = 0;
  if (cpu_addr && (!syscall_user_writable(cpu_addr, sizeof(cpu)) ||
                   !vmm_copy_to_user(syscall_active_as(), cpu_addr, &cpu, sizeof(cpu)))) {
    return -EFAULT;
  }
  if (node_addr && (!syscall_user_writable(node_addr, sizeof(node)) ||
                    !vmm_copy_to_user(syscall_active_as(), node_addr, &node, sizeof(node)))) {
    return -EFAULT;
  }
  return 0;
}

int sys_priority(int which, int who, bool set, int value) {
  enum { PROCESS = 0, GROUP = 1, USER = 2 };
  if (which < PROCESS || which > USER) { return -EINVAL; }
  const struct domain *self = cell_current_domain_internal();
  uint32_t uid = self->uid;
  if (which == USER && who && !userns_translate(self->user_ns, false, (uint32_t)who, &uid)) { return -ESRCH; }
  int id = who ? pidns_global(pidns_current(), who) : (which == GROUP ? self->pgrp_id : cell_current_tid());
  if (which != USER && id <= 0) { return -ESRCH; }
  if (value < -20) { value = -20; }
  if (value > 19) { value = 19; }
  int best = 20, error = 0;
  for (size_t i = 0; i < cell_thread_slot_limit(); ++i) {
    struct thread *t = cell_thread_slot(i);
    if (!t->domain || t->state == THREAD_UNUSED || !pidns_self_view(t->tid)) { continue; }
    if (which == PROCESS ? t->tid != id : which == GROUP ? t->domain->pgrp_id != id : t->domain->uid != uid) {
      continue;
    }
    if (t->nice < best) { best = t->nice; }
    if (!set) { continue; }
    if (!cell_ns_capable(t->domain->user_ns, CAP_SYS_NICE)) {
      if (self->euid != t->domain->uid && self->euid != t->domain->euid) {
        error = -EPERM;
        continue;
      }
      if (value < t->nice) {
        error = -13;
        continue;
      }
    }
    t->nice = value;
  }
  if (best == 20) { return -ESRCH; }
  // Linux returns 1..40 to avoid negative syscall results for nice levels.
  return set ? error : 20 - best;
}
