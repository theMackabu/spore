#include "abi/linux/shared/usercopy.h"
#include "fs/procfs.h"
#include "handlers.h"
#include "lib/kprintf.h"
#include "lib/mem.h"
#include "proc/domain.h"
#include "proc/epoll.h"
#include "proc/fd.h"
#include "proc/memory.h"
#include "proc/pid_namespace.h"
#include "proc/seccomp.h"
#include "proc/thread.h"

enum {
  PR_SET_PDEATHSIG = 1,
  PR_GET_PDEATHSIG = 2,
  PR_GET_DUMPABLE = 3,
  PR_SET_DUMPABLE = 4,
  PR_SET_NAME = 15,
  PR_GET_NAME = 16,
  PR_CAPBSET_READ = 23,
  PR_CAPBSET_DROP = 24,
  PR_GET_SECCOMP = 21,
  PR_SET_SECCOMP = 22,
  PR_SET_CHILD_SUBREAPER = 36,
  PR_GET_CHILD_SUBREAPER = 37,
  PR_SET_NO_NEW_PRIVS = 38,
  PR_GET_NO_NEW_PRIVS = 39,
  PR_SET_MDWE = 65,
  PR_GET_MDWE = 66,
  PR_SET_VMA = 0x53564d41,
  PR_SET_VMA_ANON_NAME = 0,
  EPERM = 1,
  ESRCH = 3,
  EFAULT = 14,
  EINVAL = 22,
};

int64_t sys_prctl(uint64_t option, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5) {
  switch (option) {
  case PR_SET_PDEATHSIG:
    return cell_set_parent_death_signal(cell_current_thread_internal(), arg2);
  case PR_GET_PDEATHSIG: {
    int32_t signal = cell_current_thread_internal()->parent_death_signal;
    return syscall_user_writable(arg2, sizeof(signal)) &&
               vmm_copy_to_user(syscall_active_as(), arg2, &signal, sizeof(signal))
             ? 0
             : -EFAULT;
  }
  case PR_CAPBSET_READ:
  case PR_CAPBSET_DROP:
    return arg2 > 40 || arg3 || arg4 || arg5 ? -EINVAL : cell_cap_bound(option == PR_CAPBSET_DROP, arg2);
  case PR_GET_SECCOMP:
    return cell_current_domain_internal()->filter ? 2 : 0;
  case PR_SET_SECCOMP:
    return arg2 == 2 ? sys_seccomp(1, 0, arg3) : -EINVAL;
  case PR_GET_DUMPABLE:
    return !cell_current_domain_internal()->nondumpable;
  case PR_SET_DUMPABLE:
    if (arg2 > 1 || arg3 || arg4 || arg5) { return -EINVAL; }
    cell_current_domain_internal()->nondumpable = !arg2;
    return 0;
  case PR_SET_NAME: {
    char name[16] = {0};
    if (arg2 == 0) { return -(int64_t)EFAULT; }
    for (size_t i = 0; i < sizeof(name); ++i) {
      if (!syscall_user_readable(arg2 + i, 1) || !vmm_copy_from_user(syscall_active_as(), &name[i], arg2 + i, 1)) {
        return -(int64_t)EFAULT;
      }
      if (name[i] == '\0') {
        cell_set_current_name(name);
        return 0;
      }
    }
    name[sizeof(name) - 1] = '\0';
    cell_set_current_name(name);
    return 0;
  }
  case PR_GET_NAME: {
    char name[16] = {0};
    const char *current = cell_current_name();
    size_t i = 0;
    for (; i + 1 < sizeof(name) && current[i] != '\0'; ++i) {
      name[i] = current[i];
    }
    name[i] = '\0';
    return syscall_user_writable(arg2, sizeof(name)) && vmm_copy_to_user(syscall_active_as(), arg2, name, sizeof(name))
             ? 0
             : -(int64_t)EFAULT;
  }
  case PR_SET_CHILD_SUBREAPER:
    cell_current_domain_internal()->child_subreaper = arg2 != 0;
    return 0;
  case PR_GET_CHILD_SUBREAPER: {
    int32_t value = cell_current_domain_internal()->child_subreaper;
    return syscall_user_writable(arg2, sizeof(value)) &&
               vmm_copy_to_user(syscall_active_as(), arg2, &value, sizeof(value))
             ? 0
             : -EFAULT;
  }
  case PR_SET_NO_NEW_PRIVS:
    if (arg2 != 1 || arg3 || arg4 || arg5) { return -EINVAL; }
    cell_current_thread_internal()->no_new_privs = true;
    return 0;
  case PR_GET_NO_NEW_PRIVS:
    if (arg2 || arg3 || arg4 || arg5) { return -EINVAL; }
    return cell_current_thread_internal()->no_new_privs;
  case PR_SET_MDWE: {
    if (arg3 || arg4 || arg5 || (arg2 & ~(uint64_t)(MDWE_REFUSE_EXEC_GAIN | MDWE_NO_INHERIT)) ||
        arg2 == MDWE_NO_INHERIT) {
      return -EINVAL;
    }
    struct user_address_space *as = syscall_active_as();
    if (as->mdwe && as->mdwe != arg2) { return -EPERM; }
    as->mdwe = (uint8_t)arg2;
    return 0;
  }
  case PR_GET_MDWE:
    if (arg2 || arg3 || arg4 || arg5) { return -EINVAL; }
    return syscall_active_as()->mdwe;
  case PR_SET_VMA:
    return arg2 == PR_SET_VMA_ANON_NAME ? 0 : -(int64_t)EINVAL;
  default:
    kprintf("[kernel] prctl option=%d unsupported pid=%d name=%s\n", (int)option, cell_current_pid(),
            cell_current_name());
    return -(int64_t)EINVAL;
  }
}

int64_t sys_sched_getscheduler(int tid) {
  if (tid < 0) { return -EINVAL; }
  if (tid && !cell_find_thread(pidns_global(pidns_current(), tid))) { return -ESRCH; }
  return 0;
}

int64_t sys_sched_getparam(int tid, uint64_t param) {
  if (!param) { return -EINVAL; }
  int64_t policy = sys_sched_getscheduler(tid);
  if (policy < 0) { return policy; }
  int32_t priority = 0;
  return syscall_user_writable(param, sizeof(priority)) &&
             vmm_copy_to_user(syscall_active_as(), param, &priority, sizeof(priority))
           ? 0
           : -EFAULT;
}

static int compare_ids(uint64_t a, uint64_t b) {
  return a == b ? 0 : a < b ? 1 : 2;
}

int sys_kcmp(int pid1, int pid2, int type, uint64_t idx1, uint64_t idx2) {
  enum { FILE = 0, VM = 1, FILES = 2, FS = 3, SIGHAND = 4, IO = 5, SYSVSEM = 6, EPOLL_TFD = 7 };
  struct thread *a = cell_find_thread(pidns_global(pidns_current(), pid1));
  struct thread *b = cell_find_thread(pidns_global(pidns_current(), pid2));
  if (!a || !b) { return -ESRCH; }
  if (!vfs_proc_may_inspect(a->domain) || !vfs_proc_may_inspect(b->domain)) { return -EPERM; }
  switch (type) {
  case FILE:
  case EPOLL_TFD: {
    const struct open_file *left = cell_file_at(a->domain, idx1);
    const struct open_file *right;
    if (!left) { return -9; }
    if (type == EPOLL_TFD) {
      struct {
        uint32_t epfd, fd, offset;
      } slot;
      if (!syscall_user_readable(idx2, sizeof(slot)) ||
          !vmm_copy_from_user(syscall_active_as(), &slot, idx2, sizeof(slot))) {
        return -EFAULT;
      }
      const struct open_file *ep = cell_file_at(b->domain, slot.epfd);
      if (!ep) { return -9; }
      if (ep->type != OPEN_EPOLL) { return -EINVAL; }
      right = cell_epoll_target(ep, slot.fd, slot.offset);
      if (!right) { return -2; }
    } else {
      right = cell_file_at(b->domain, idx2);
      if (!right) { return -9; }
    }
    return compare_ids(left->file_id, right->file_id);
  }
  case VM:
    return compare_ids(cell_domain_as(a->domain)->context_id, cell_domain_as(b->domain)->context_id);
  case FILES:
  case FS:
  case SIGHAND:
    return compare_ids(a->domain->id, b->domain->id);
  case IO:
  case SYSVSEM:
    return -95;
  default:
    return -EINVAL;
  }
}

// The Linux ABI uses a fixed, bottom-up address layout. Accept the flags
// describing that layout and reject modes that require a different ABI.
int sys_personality(uint32_t persona) {
  enum { ADDR_NO_RANDOMIZE = 0x40000, ADDR_COMPAT_LAYOUT = 0x200000 };
  struct thread *t = cell_current_thread_internal();
  uint32_t previous = t->personality;
  if (persona != UINT32_MAX) {
    if (persona & ~(ADDR_NO_RANDOMIZE | ADDR_COMPAT_LAYOUT)) { return -EINVAL; }
    t->personality = persona;
  }
  return (int)previous;
}
