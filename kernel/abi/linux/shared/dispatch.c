#include "abi/linux/shared/dispatch.h"
#include "abi/linux/shared/fd/handlers.h"
#include "abi/linux/shared/fs/handlers.h"
#include "abi/linux/shared/mm/handlers.h"
#include "abi/linux/shared/net/handlers.h"
#include "abi/linux/shared/proc/handlers.h"
#include "abi/linux/shared/system/handlers.h"
#include "abi/linux/shared/time/handlers.h"
#include "abi/linux/shared/usercopy.h"
#include "arch/platform.h"
#include "arch/regs.h"
#include "arch/signal_frame.h"
#include "fs/vfs.h"
#include "init/app.h"
#include "io_uring/syscalls.h"
#include "lib/kprintf.h"
#include "mm/vmm.h"
#include "numbers.h"
#include "proc/accounting.h"
#include "proc/capabilities.h"
#include "proc/domain.h"
#include "proc/eventfd.h"
#include "proc/fd.h"
#include "proc/futex.h"
#include "proc/limits.h"
#include "proc/memory.h"
#include "proc/namespace.h"
#include "proc/pid_namespace.h"
#include "proc/policy.h"
#include "proc/poll.h"
#include "proc/process.h"
#include "proc/seccomp.h"
#include "proc/signal.h"
#include "proc/signalfd.h"
#include "proc/snapshot.h"
#include "proc/thread.h"
#include "proc/timer.h"
#include "proc/trace.h"
#include "proc/user_namespace.h"
#include "proc/uts.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
  EPERM = 1,
  EFAULT = 14,
  EINVAL = 22,
  ENOSYS = 38,
};

constexpr int64_t SYSCALL_SWITCHED = CELL_SWITCHED;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wgnu-label-as-value"
static bool signal_delivers_to_current(int signal) {
  struct domain *d = cell_current_domain_internal();
  if (pidns_init_process(d) && signal > 0 && signal < 65 && d->signal_actions[signal].handler <= 1) { return false; }
  if (signal == 19 && cell_current_thread_internal()->trace.parent) return false;
  return cell_user_signal_supported(signal);
}

static int64_t record_io(struct domain *d, bool write, int64_t result) {
  ++d->io_calls[write];
  if (result > 0) { d->io_chars[write] += result; }
  return result;
}

int64_t linux_dispatch(struct trap_frame *f, uint64_t nr, const uint64_t args[6]) {
  static const void *handlers[] = {
    [SYS_LISTXATTR] = &&l_listxattr,
    [SYS_LLISTXATTR] = &&l_llistxattr,
    [SYS_FLISTXATTR] = &&l_flistxattr,
    [SYS_GETCWD] = &&l_getcwd,
    [SYS_SIGNALFD4] = &&l_signalfd4,
    [SYS_EVENTFD2] = &&l_eventfd2,
    [SYS_EPOLL_CREATE1] = &&l_epoll_create1,
    [SYS_EPOLL_CTL] = &&l_epoll_ctl,
    [SYS_EPOLL_PWAIT] = &&l_epoll_pwait,
    [SYS_DUP] = &&l_dup,
    [SYS_DUP3] = &&l_dup3,
    [SYS_FCNTL] = &&l_fcntl,
    [SYS_INOTIFY_INIT1] = &&l_inotify_init1,
    [SYS_INOTIFY_ADD_WATCH] = &&l_inotify_add_watch,
    [SYS_INOTIFY_RM_WATCH] = &&l_inotify_rm_watch,
    [SYS_FLOCK] = &&l_flock,
    [SYS_IOCTL] = &&l_ioctl,
    [SYS_MKDIRAT] = &&l_mkdirat,
    [SYS_UNLINKAT] = &&l_unlinkat,
    [SYS_SYMLINKAT] = &&l_symlinkat,
    [SYS_LINKAT] = &&l_linkat,
    [SYS_RENAMEAT] = &&l_renameat,
    [SYS_STATFS] = &&l_statfs,
    [SYS_FSTATFS] = &&l_fstatfs,
    [SYS_FACCESSAT] = &&l_faccessat,
    [SYS_FTRUNCATE] = &&l_ftruncate,
    [SYS_CHDIR] = &&l_chdir,
    [SYS_FCHDIR] = &&l_fchdir,
    [SYS_CHROOT] = &&l_chroot,
    [SYS_FCHMOD] = &&l_fchmod,
    [SYS_FCHMODAT] = &&l_fchmodat,
    [SYS_FCHOWNAT] = &&l_fchownat,
    [SYS_FCHOWN] = &&l_fchown,
    [SYS_OPENAT] = &&l_openat,
    [SYS_CLOSE] = &&l_close,
    [SYS_MKNODAT] = &&l_mknodat,
    [SYS_PIPE2] = &&l_pipe2,
    [SYS_GETDENTS64] = &&l_getdents64,
    [SYS_LSEEK] = &&l_lseek,
    [SYS_READ] = &&l_read,
    [SYS_WRITE] = &&l_write,
    [SYS_READV] = &&l_readv,
    [SYS_WRITEV] = &&l_writev,
    [SYS_PREADV] = &&l_pvector,
    [SYS_PWRITEV] = &&l_pvector,
    [SYS_PREADV2] = &&l_pvector,
    [SYS_PWRITEV2] = &&l_pvector,
    [SYS_PREAD64] = &&l_pread64,
    [SYS_PWRITE64] = &&l_pwrite64,
    [SYS_PSELECT6] = &&l_pselect6,
    [SYS_PPOLL] = &&l_ppoll,
    [SYS_READLINKAT] = &&l_readlinkat,
    [SYS_NEWFSTATAT] = &&l_newfstatat,
    [SYS_FSTAT] = &&l_fstat,
    [SYS_FSYNC] = &&l_fsync,
    [SYS_FDATASYNC] = &&l_fsync,
    [SYS_UTIMENSAT] = &&l_utimensat,
    [SYS_EXIT] = &&l_exit,
    [SYS_EXIT_GROUP] = &&l_exit_group,
    [SYS_SET_TID_ADDRESS] = &&l_set_tid_address,
    [SYS_FUTEX] = &&l_futex,
    [SYS_SET_ROBUST_LIST] = &&l_set_robust_list,
    [SYS_NANOSLEEP] = &&l_nanosleep,
    [SYS_SETITIMER] = &&l_setitimer,
    [SYS_CLOCK_GETTIME] = &&l_clock_gettime,
    [SYS_CLOCK_GETRES] = &&l_clock_getres,
    [SYS_CLOCK_NANOSLEEP] = &&l_clock_nanosleep,
    [SYS_SCHED_GETSCHEDULER] = &&l_sched_getscheduler,
    [SYS_SCHED_GETPARAM] = &&l_sched_getparam,
    [SYS_GETCPU] = &&l_getcpu,
    [SYS_SCHED_GETAFFINITY] = &&l_sched_getaffinity,
    [SYS_SCHED_YIELD] = &&l_sched_yield,
    [SYS_KILL] = &&l_kill,
    [SYS_TKILL] = &&l_tkill,
    [SYS_TGKILL] = &&l_tgkill,
    [SYS_SIGALTSTACK] = &&l_sigaltstack,
    [SYS_RT_SIGTIMEDWAIT] = &&l_rt_sigtimedwait,
    [SYS_RT_SIGSUSPEND] = &&l_rt_sigsuspend,
    [SYS_RT_SIGACTION] = &&l_rt_sigaction,
    [SYS_RT_SIGPROCMASK] = &&l_rt_sigprocmask,
    [SYS_RT_SIGRETURN] = &&l_rt_sigreturn,
    [SYS_SETFSUID] = &&l_setfsid,
    [SYS_SETFSGID] = &&l_setfsid,
    [SYS_TIMES] = &&l_times,
    [SYS_SETGID] = &&l_setgid,
    [SYS_SETUID] = &&l_setuid,
    [SYS_SET_PGID] = &&l_setpgid,
    [SYS_GET_PGID] = &&l_getpgid,
    [SYS_GET_SID] = &&l_getsid,
    [SYS_SETSID] = &&l_setsid,
    [SYS_SETRESUID] = &&l_setresuid,
    [SYS_GETRESUID] = &&l_getresuid,
    [SYS_SETRESGID] = &&l_setresgid,
    [SYS_GETRESGID] = &&l_getresgid,
    [SYS_CAPGET] = &&l_capget,
    [SYS_CAPSET] = &&l_capset,
    [SYS_SECCOMP] = &&l_seccomp,
    [SYS_GETGROUPS] = &&l_getgroups,
    [SYS_SETGROUPS] = &&l_setgroups,
    [SYS_UNAME] = &&l_uname,
    [SYS_PIVOT_ROOT] = &&l_pivot_root,
    [SYS_MOUNT] = &&l_mount,
    [SYS_UMOUNT2] = &&l_umount2,
    [SYS_UNSHARE] = &&l_unshare,
    [SYS_SETDOMAINNAME] = &&l_setdomainname,
    [SYS_SETHOSTNAME] = &&l_sethostname,
    [SYS_GETRLIMIT] = &&l_getrlimit,
    [SYS_SETRLIMIT] = &&l_setrlimit,
    [SYS_GETRUSAGE] = &&l_getrusage,
    [SYS_UMASK] = &&l_umask,
#ifndef SPORE_NATIVE_PORT
    [SYS_PTRACE] = &&l_ptrace,
#endif
    [SYS_PRCTL] = &&l_prctl,
    [SYS_GETTIMEOFDAY] = &&l_gettimeofday,
    [SYS_GETPID] = &&l_getpid,
    [SYS_GETPPID] = &&l_getppid,
    [SYS_GETUID] = &&l_getuid,
    [SYS_GETEUID] = &&l_geteuid,
    [SYS_GETGID] = &&l_getgid,
    [SYS_GETEGID] = &&l_getegid,
    [SYS_GETTID] = &&l_gettid,
    [SYS_SYSLOG] = &&l_syslog,
    [SYS_SYSINFO] = &&l_sysinfo,
    [SYS_SOCKET] = &&l_socket,
    [SYS_SOCKETPAIR] = &&l_socketpair,
    [SYS_BIND] = &&l_bind,
    [SYS_LISTEN] = &&l_listen,
    [SYS_ACCEPT] = &&l_accept,
    [SYS_CONNECT] = &&l_connect,
    [SYS_GETSOCKNAME] = &&l_getsockname,
    [SYS_GETPEERNAME] = &&l_getpeername,
    [SYS_SENDTO] = &&l_sendto,
    [SYS_RECVFROM] = &&l_recvfrom,
    [SYS_SETSOCKOPT] = &&l_setsockopt,
    [SYS_GETSOCKOPT] = &&l_getsockopt,
    [SYS_SHUTDOWN] = &&l_shutdown,
    [SYS_SENDMSG] = &&l_sendmsg,
    [SYS_RECVMSG] = &&l_recvmsg,
    [SYS_ACCEPT4] = &&l_accept4,
    [SYS_BRK] = &&l_brk,
    [SYS_MUNMAP] = &&l_munmap,
    [SYS_MREMAP] = &&l_mremap,
    [SYS_CLONE] = &&l_clone,
    [SYS_EXECVE] = &&l_execve,
    [SYS_MMAP] = &&l_mmap,
    [SYS_MPROTECT] = &&l_mprotect,
    [SYS_MSYNC] = &&l_msync,
    [SYS_MADVISE] = &&l_madvise,
    [SYS_WAIT4] = &&l_wait4,
    [SYS_PRLIMIT64] = &&l_prlimit64,
    [SYS_RENAMEAT2] = &&l_renameat2,
    [SYS_GETRANDOM] = &&l_getrandom,
    [SYS_MEMFD_CREATE] = &&l_memfd_create,
    [SYS_MEMBARRIER] = &&l_membarrier,
    [SYS_STATX] = &&l_statx,
    [SYS_RSEQ] = &&l_rseq,
    [SYS_IO_URING_SETUP] = &&l_uring_setup,
    [SYS_IO_URING_ENTER] = &&l_uring_enter,
    [SYS_IO_URING_REGISTER] = &&l_uring_register,
    [SYS_PIDFD_OPEN] = &&l_pidfd_open,
    [SYS_CLONE3] = &&l_clone3,
    [SYS_CLOSE_RANGE] = &&l_close_range,
    [SYS_FACCESSAT2] = &&l_faccessat2,
    [SYS_EPOLL_PWAIT2] = &&l_epoll_pwait2,
    [SYS_MINCORE] = &&l_mincore,
    [SYS_RT_SIGQUEUEINFO] = &&l_rt_sigqueueinfo,
    [SYS_RT_TGSIGQUEUEINFO] = &&l_rt_tgsigqueueinfo,
    [SYS_PIDFD_SEND_SIGNAL] = &&l_pidfd_send_signal,
    [SYS_WAITID] = &&l_waitid,
    [SYS_COPY_FILE_RANGE] = &&l_copy_file_range,
    [SYS_SENDFILE] = &&l_sendfile,
    [SYS_SPLICE] = &&l_splice,
    [SYS_TEE] = &&l_tee,
    [SYS_SENDMMSG] = &&l_sendmmsg,
    [SYS_RECVMMSG] = &&l_recvmmsg,
    [SYS_TIMERFD_CREATE] = &&l_timerfd_create,
    [SYS_TIMERFD_SETTIME] = &&l_timerfd_settime,
    [SYS_TIMERFD_GETTIME] = &&l_timerfd_gettime,
    [SYS_TIMER_CREATE] = &&l_timer_create,
    [SYS_TIMER_GETTIME] = &&l_timer_gettime,
    [SYS_TIMER_GETOVERRUN] = &&l_timer_getoverrun,
    [SYS_TIMER_SETTIME] = &&l_timer_settime,
    [SYS_TIMER_DELETE] = &&l_timer_delete,
    [SYS_SCHED_SETAFFINITY] = &&l_sched_setaffinity,
    [SYS_GETPRIORITY] = &&l_getpriority,
    [SYS_SETPRIORITY] = &&l_setpriority,
    [SYS_FADVISE64] = &&l_fadvise64,
    [SYS_OPENAT2] = &&l_openat2,
    [SYS_FUTEX_WAITV] = &&l_futex_waitv,
    [SYS_KCMP] = &&l_kcmp,
    [SYS_PERSONALITY] = &&l_personality,
    [SYS_SETNS] = &&l_setns,
    [SYS_MLOCK] = &&l_mlock,
    [SYS_MUNLOCK] = &&l_munlock,
    [SYS_MLOCK2] = &&l_mlock2,
    [SYS_MLOCKALL] = &&l_mlockall,
    [SYS_MUNLOCKALL] = &&l_munlockall,
    [SYS_FALLOCATE] = &&l_fallocate,
    [SYS_SETXATTR] = &&l_setxattr,
    [SYS_LSETXATTR] = &&l_lsetxattr,
    [SYS_FSETXATTR] = &&l_fsetxattr,
    [SYS_GETXATTR] = &&l_getxattr,
    [SYS_LGETXATTR] = &&l_lgetxattr,
    [SYS_FGETXATTR] = &&l_fgetxattr,
    [SYS_REMOVEXATTR] = &&l_removexattr,
    [SYS_LREMOVEXATTR] = &&l_lremovexattr,
    [SYS_FREMOVEXATTR] = &&l_fremovexattr,
    [SYS_PROCESS_VM_READV] = &&l_process_vm_readv,
    [SYS_PERF_EVENT_OPEN] = &&l_perf_event_open,
    [SYS_BPF] = &&l_bpf,
    [SYS_SHMGET] = &&l_shmget,
    [SYS_SHMCTL] = &&l_shmctl,
    [SYS_SHMAT] = &&l_shmat,
    [SYS_SHMDT] = &&l_shmdt,
    [SYS_SEMGET] = &&l_semget,
    [SYS_SEMCTL] = &&l_semctl,
    [SYS_SEMTIMEDOP] = &&l_semtimedop,
    [SYS_SEMOP] = &&l_semop,
    [SYS_MSGGET] = &&l_msgget,
    [SYS_MSGCTL] = &&l_msgctl,
    [SYS_MSGRCV] = &&l_msgrcv,
    [SYS_MSGSND] = &&l_msgsnd,
    [SYS_MQ_OPEN] = &&l_mq_open,
    [SYS_MQ_UNLINK] = &&l_mq_unlink,
    [SYS_MQ_TIMEDSEND] = &&l_mq_timedsend,
    [SYS_MQ_TIMEDRECEIVE] = &&l_mq_timedreceive,
    [SYS_MQ_NOTIFY] = &&l_mq_notify,
    [SYS_MQ_GETSETATTR] = &&l_mq_getsetattr,
    [SYS_USERFAULTFD] = &&l_userfaultfd,
    [SYS_LANDLOCK_CREATE_RULESET] = &&l_landlock_create_ruleset,
    [SYS_LANDLOCK_ADD_RULE] = &&l_landlock_add_rule,
    [SYS_LANDLOCK_RESTRICT_SELF] = &&l_landlock_restrict_self,
    [SYS_RT_SIGPENDING] = &&l_rt_sigpending,
    [SYS_FCHMODAT2] = &&l_fchmodat2,
  };
  static const void *spore_dispatch[] = {
    [SYS_SPORE_SNAPSHOT - SYS_SPORE_SNAPSHOT] = &&l_spore_snapshot,
    [SYS_SPORE_SPAWN - SYS_SPORE_SNAPSHOT] = &&l_spore_spawn,
    [SYS_SPORE_REAP - SYS_SPORE_SNAPSHOT] = &&l_spore_reap,
    [SYS_SPORE_RESIDENT - SYS_SPORE_SNAPSHOT] = &&l_spore_resident,
    [SYS_SPORE_SET_BUDGET - SYS_SPORE_SNAPSHOT] = &&l_spore_set_budget,
    [SYS_SPORE_APPLY_POLICY - SYS_SPORE_SNAPSHOT] = &&l_spore_apply_policy,
    [SYS_SPORE_SHUTDOWN - SYS_SPORE_SNAPSHOT] = &&l_spore_shutdown,
    [SYS_SPORE_PROCINFO - SYS_SPORE_SNAPSHOT] = &&l_spore_procinfo,
    [SYS_SPORE_FSINFO - SYS_SPORE_SNAPSHOT] = &&l_spore_fsinfo,
    [SYS_SPORE_MOUNTINFO - SYS_SPORE_SNAPSHOT] = &&l_spore_mountinfo,
    [SYS_SPORE_NET_CONFIG - SYS_SPORE_SNAPSHOT] = &&l_spore_net_config,
  };
  struct domain *caller = cell_current_domain_internal();
  uint64_t a0 = args[0];
  uint64_t a1 = args[1];
  uint64_t a2 = args[2];
  uint64_t a3 = args[3];
  uint64_t a4 = args[4];
  uint64_t a5 = args[5];

  if (!cell_syscall_allowed(nr)) {
    kprintf("[kernel] syscall denied nr=%d\n", (int)nr);
    return -(int64_t)EPERM;
  }

  if (nr < sizeof(handlers) / sizeof(handlers[0]) && handlers[nr] != NULL) { goto *handlers[nr]; }
  if (nr >= SYS_SPORE_SNAPSHOT) {
    uint64_t spore_index = nr - SYS_SPORE_SNAPSHOT;
    if (spore_index < sizeof(spore_dispatch) / sizeof(spore_dispatch[0]) && spore_dispatch[spore_index] != NULL) {
      goto *spore_dispatch[spore_index];
    }
  }
  goto l_unknown;

l_sched_yield:
  // A syscall-exit stop already yields to the scheduler.
  if (cell_current_thread_internal()->trace.syscalls) { return 0; }
  trap_set_result(f, 0);
  cell_schedule(f);
  return SYSCALL_SWITCHED;
l_read:
  return record_io(caller, false, sys_read(f, a0, a1, a2));
l_write:
  return record_io(caller, true, sys_write(f, a0, a1, a2));
l_readv:
  return record_io(caller, false, sys_vector_io(f, a0, a1, a2, false));
l_writev:
  return record_io(caller, true, sys_vector_io(f, a0, a1, a2, true));
l_pvector: {
  bool v2 = nr == SYS_PREADV2 || nr == SYS_PWRITEV2;
  bool write = nr == SYS_PWRITEV || nr == SYS_PWRITEV2;
  if (v2 && (uint32_t)a5) { return -95; }
  if (v2 && a3 == UINT64_MAX) { return record_io(caller, write, sys_vector_io(f, a0, a1, a2, write)); }
  if (a3 > INT64_MAX) { return -EINVAL; }
  return record_io(caller, write, sys_positioned_vector_io(a0, a1, a2, a3, write));
}
l_pread64:
  return record_io(caller, false, sys_pread64(a0, a1, a2, a3));
l_pwrite64:
  return record_io(caller, true, sys_pwrite64(a0, a1, a2, a3));
l_pselect6:
  return sys_pselect6(f, a0, a1, a2, a3, a4, a5);
l_ppoll:
  return sys_ppoll(f, a0, a1, a2, a3, a4);
l_signalfd4: {
  uint64_t mask;
  if (a2 != sizeof(mask)) { return -22; }
  if (!syscall_user_readable(a1, sizeof(mask)) || !vmm_copy_from_user(syscall_active_as(), &mask, a1, sizeof(mask))) {
    return -14;
  }
  return cell_signalfd((int)a0, mask, (unsigned)a3);
}
l_eventfd2:
  return cell_fd_eventfd(a0, (int)a1);
l_epoll_create1:
  return cell_fd_epoll_create((int)a0);
l_epoll_ctl:
  return sys_epoll_ctl(a0, a1, a2, a3);
l_epoll_pwait:
  return sys_epoll_pwait(f, a0, a1, a2, a3, a4, a5, false);
l_inotify_init1:
  return sys_inotify_init1(a0);
l_inotify_add_watch:
  return sys_inotify_add_watch(a0, a1, a2);
l_inotify_rm_watch:
  return sys_inotify_rm_watch(a0, a1);
l_nanosleep:
  return sys_clock_nanosleep(f, 1, 0, a0, a1);
l_clock_nanosleep:
  return sys_clock_nanosleep(f, a0, a1, a2, a3);
l_exit:
  cell_exit_thread_current((int)a0, f);
  return SYSCALL_SWITCHED;
l_exit_group:
  cell_exit_group_current((int)a0, f);
  return SYSCALL_SWITCHED;
l_pidfd_open:
  return cell_pidfd_open((int)a0, (unsigned)a1);
l_getpid:
  return pidns_self_view(cell_current_pid());
l_getppid:
  return pidns_self_view(cell_current_ppid());
l_gettid:
  return pidns_self_view(cell_current_tid());
l_setpgid:
  return cell_setpgid((int)a0, (int)a1);
l_getpgid:
  return cell_getpgid((int)a0);
l_getsid:
  return cell_getsid((int)a0);
l_setsid:
  return cell_setsid_current();
l_getuid:
  return userns_visible(cell_current_domain_internal()->user_ns, false, cell_current_uid());
l_geteuid:
  return userns_visible(cell_current_domain_internal()->user_ns, false, cell_current_euid());
l_getgid:
  return userns_visible(cell_current_domain_internal()->user_ns, true, cell_current_gid());
l_getegid:
  return userns_visible(cell_current_domain_internal()->user_ns, true, cell_current_egid());
l_setuid:
  return sys_set_ids(false, true, a0, UINT32_MAX, UINT32_MAX);
l_setgid:
  return sys_set_ids(true, true, a0, UINT32_MAX, UINT32_MAX);
l_clone:
  return sys_clone(f, a0, a1, a2, a3, a4);
l_futex: {
  int64_t rc = sys_futex(f, a0, a1, a2, a3, a4, a5);
  return rc == CELL_SWITCHED ? SYSCALL_SWITCHED : rc;
}
l_execve:
  return sys_execve(f, a0, a1, a2);
l_wait4: {
  int rc = cell_wait4_options((int)a0, a1, (int)a2, a3, f);
  return rc == CELL_SWITCHED ? SYSCALL_SWITCHED : rc;
}
l_kill:
  return cell_kill((int)a0, (int)a1);
l_tkill:
  if ((int)a0 == pidns_self_view(cell_current_tid()) && signal_delivers_to_current((int)a1)) {
    trap_set_result(f, 0);
    return cell_signal_current((int)a1, f) ? SYSCALL_SWITCHED : 0;
  }
  return cell_tkill((int)a0, (int)a1);
l_tgkill:
  if ((int)a0 == pidns_self_view(cell_current_pid()) && (int)a1 == pidns_self_view(cell_current_tid()) &&
      signal_delivers_to_current((int)a2)) {
    trap_set_result(f, 0);
    return cell_signal_current((int)a2, f) ? SYSCALL_SWITCHED : 0;
  }
  return cell_tgkill((int)a0, (int)a1, (int)a2);
l_rt_sigtimedwait:
  return sys_rt_sigtimedwait(f, a0, a1, a2, a3);
l_rt_sigsuspend:
  return sys_rt_sigsuspend(f, a0, a1);
l_rt_sigaction:
  return cell_rt_sigaction((int)a0, a1, a2, a3);
l_rt_sigprocmask:
  return sys_rt_sigprocmask(f, a0, a1, a2, a3);
l_rt_sigreturn:
  return cell_rt_sigreturn(f) == 0 ? SYSCALL_SWITCHED : -(int64_t)EFAULT;
l_sigaltstack:
  return sys_sigaltstack(f, a0, a1);
l_setitimer:
  return sys_setitimer(a0, a1, a2);
l_setfsid:
  return cell_setfsid(nr == SYS_SETFSGID, a0);
l_times:
  return sys_times(a0);
l_spore_snapshot:
  return snapshot_create_current();
l_spore_spawn:
  return snapshot_spawn((int)a0, a1, a2, f);
l_spore_reap: {
  int rc = snapshot_reap((int)a0, a1, f);
  return rc == CELL_SWITCHED ? SYSCALL_SWITCHED : rc;
}
l_spore_resident:
  return (int64_t)cell_resident_pages(a0, a0 + a1);
l_spore_set_budget: {
  int pid = pidns_global(pidns_current(), (int)a0);
  return a0 && !pid ? -3 : cell_set_budget(pid, a1);
}
l_spore_apply_policy: {
  char manifest[sizeof("fs:/tmp;exec:") + CELL_PATH_MAX];
  if (!syscall_copy_string_from_user(a0, manifest, sizeof(manifest))) { return -(int64_t)EFAULT; }
  int rc = cell_apply_policy(manifest);
  return rc == 0 ? 0 : -(int64_t)EPERM;
}
l_spore_shutdown:
  if (app_mode || pidns_current()) { return -EPERM; }
  if (!cell_capable(CAP_SYS_BOOT)) {
    kprintf("[kernel] shutdown denied uid=%d euid=%d\n", (int)cell_current_uid(), (int)cell_current_euid());
    return -(int64_t)EPERM;
  }
  (void)vfs_sync();
  if (a0 == 1) {
    kprintf("[kernel] reboot\n");
    arch_reboot();
  } else {
    kprintf("[kernel] shutdown\n");
    arch_poweroff();
  }
  return 0;
l_spore_procinfo:
  return sys_spore_procinfo(a0, a1);
l_spore_fsinfo:
  return sys_spore_fsinfo(a0);
l_spore_mountinfo:
  return sys_spore_mountinfo(a0, a1);
l_spore_net_config:
  return sys_spore_net_config(a0, a1);
l_brk:
  return sys_brk(a0);
l_mmap:
  return sys_mmap(a0, a1, a2, a3, a4, a5);
l_munmap:
  return sys_munmap(a0, a1);
l_mprotect:
  return sys_mprotect(a0, a1, a2);
l_msync:
  return sys_msync(a0, a1, a2);
l_madvise:
  return sys_madvise(a0, a1, a2);
l_mremap:
  return sys_mremap(a0, a1, a2, a3, a4);
l_memfd_create:
  return sys_memfd_create(a0, a1);
l_socket:
  return sys_socket(a0, a1, a2);
l_socketpair:
  return sys_socketpair(a0, a1, a2, a3);
l_bind:
  return sys_bind(a0, a1, a2);
l_listen:
  return sys_listen(a0, a1);
l_accept:
  return sys_accept4(f, a0, a1, a2, 0);
l_accept4:
  return sys_accept4(f, a0, a1, a2, a3);
l_connect:
  return sys_connect(f, a0, a1, a2);
l_sendto:
  return sys_sendto(f, a0, a1, a2, a3, a4, a5);
l_recvfrom:
  return sys_recvfrom(f, a0, a1, a2, a3, a4, a5);
l_sendmsg:
  return sys_sendmsg(f, a0, a1, a2);
l_recvmsg:
  return sys_recvmsg(f, a0, a1, a2);
l_getsockname:
  return sys_socket_name(a0, a1, a2, false);
l_getpeername:
  return sys_socket_name(a0, a1, a2, true);
l_setsockopt:
  return sys_setsockopt(a0, a1, a2, a3, a4);
l_getsockopt:
  return sys_getsockopt(a0, a1, a2, a3, a4);
l_shutdown:
  return sys_shutdown(a0, a1);
l_openat:
  return sys_openat(f, a0, a1, a2, a3);
l_close:
  return cell_fd_close((int)a0);
l_close_range:
  return sys_close_range(a0, a1, a2);
l_pipe2:
  return cell_fd_pipe2(a0, (int)a1);
l_lseek:
  return cell_fd_lseek((int)a0, (int64_t)a1, (int)a2);
l_listxattr:
  return sys_xattr(XATTR_LIST, 0, a0, 0, a1, a2, 0);
l_llistxattr:
  return sys_xattr(XATTR_LIST, 1, a0, 0, a1, a2, 0);
l_flistxattr:
  return sys_xattr(XATTR_LIST, 2, a0, 0, a1, a2, 0);
l_fstat:
  return sys_fstat(a0, a1);
l_newfstatat:
  return sys_newfstatat(a0, a1, a2, a3);
l_faccessat:
  return sys_faccessat(a0, a1, a2, 0);
l_faccessat2:
  return sys_faccessat(a0, a1, a2, a3);
l_getdents64:
  return sys_getdents64(a0, a1, a2);
l_readlinkat:
  return sys_readlinkat(a0, a1, a2, a3);
l_utimensat:
  return sys_utimensat(a0, a1, a2, a3);
l_dup:
  return cell_fd_dup((int)a0, 0);
l_dup3:
  return cell_fd_dup3((int)a0, (int)a1, (int)a2);
l_fcntl:
  return sys_fcntl(f, a0, a1, a2);
l_flock: { return cell_fd_flock((int)a0, (int)a1, f); }
l_getcwd:
  return sys_getcwd(a0, a1);
l_getrlimit:
  return sys_prlimit64(0, a0, 0, a1);
l_setrlimit:
  return sys_prlimit64(0, a0, a1, 0);
l_getrusage:
  return sys_getrusage((int)a0, a1);
l_prlimit64:
  return sys_prlimit64(a0, a1, a2, a3);
l_syslog:
  return sys_syslog(a0, a1, a2);
l_sysinfo:
  return sys_sysinfo(a0);
l_setresuid:
  return sys_set_ids(false, false, a0, a1, a2);
l_getresuid:
  return sys_getres_ids(false, a0, a1, a2);
l_setresgid:
  return sys_set_ids(true, false, a0, a1, a2);
l_getresgid:
  return sys_getres_ids(true, a0, a1, a2);
l_capget:
  return sys_capabilities(false, a0, a1);
l_capset:
  return sys_capabilities(true, a0, a1);
l_seccomp:
  return sys_seccomp(a0, a1, a2);
l_getgroups:
  return sys_getgroups((int)a0, a1);
l_setgroups:
  return sys_setgroups(a0, a1);
l_uname:
  return sys_uname(a0, SPORE_MACHINE);
l_pivot_root:
  return sys_pivot_root(a0, a1);
l_mount:
  return sys_mount(a0, a1, a2, a3, a4);
l_umount2:
  return sys_umount2(a0, a1);
l_unshare:
  if ((a0 & CLONE_NEWPID) && cell_current_domain_internal()->child_pid_ns != pidns_current()) { return -22; }
  return cell_unshare_namespaces(cell_current_thread_internal(), a0);
l_setdomainname:
  return sys_set_uts_name(false, a0, a1);
l_sethostname:
  return sys_set_uts_name(true, a0, a1);
l_umask:
  return cell_set_umask(a0);
#ifndef SPORE_NATIVE_PORT
l_ptrace:
  return trace_request(a0, (int)a1, a2, a3);
#endif
l_prctl:
  return sys_prctl(a0, a1, a2, a3, a4);
l_chroot:
  return sys_chroot(a0);
l_set_robust_list:
  return cell_set_robust_list_current(a0);
l_sched_getscheduler:
  return sys_sched_getscheduler((int)a0);
l_sched_getparam:
  return sys_sched_getparam((int)a0, a1);
l_getcpu:
  return sys_getcpu(a0, a1);
l_sched_getaffinity:
  return sys_sched_getaffinity((int)a0, a2, a1);
l_set_tid_address:
  return cell_set_tid_address_current(a0);
l_ioctl:
  return sys_ioctl(a0, a1, a2);
l_mknodat:
  return sys_mknodat(a0, a1, a2);
l_mkdirat:
  return sys_mkdirat(a0, a1, a2);
l_linkat:
  return sys_linkat(a0, a1, a2, a3, a4);
l_symlinkat:
  return sys_symlinkat(a0, a1, a2);
l_unlinkat:
  return sys_unlinkat(a0, a1, a2);
l_renameat:
  return sys_renameat(a0, a1, a2, a3, 0);
l_renameat2:
  return sys_renameat(a0, a1, a2, a3, a4);
l_statfs:
  return sys_statfs(a0, a1);
l_fstatfs:
  return sys_fstatfs(a0, a1);
l_statx:
  return sys_statx(a0, a1, a2, a3, a4);
l_fchmod:
  return sys_fchmod(a0, a1);
l_fchmodat:
  return sys_fchmodat(a0, a1, a2, 0);
l_fchmodat2:
  return sys_fchmodat(a0, a1, a2, a3);
l_fchownat:
  return sys_fchownat(a0, a1, a2, a3, a4);
l_fchown:
  return sys_fchown(a0, a1, a2);
l_ftruncate:
  return sys_ftruncate(a0, a1);
l_chdir:
  return sys_chdir(a0);
l_fchdir:
  return sys_fchdir(a0);
l_fsync:
  return sys_fsync(a0);
l_getrandom:
  return sys_getrandom(a0, a1, a2);
l_clock_gettime:
  return sys_clock_gettime(a0, a1);
l_clock_getres:
  return sys_clock_getres(a0, a1);
l_gettimeofday:
  return sys_gettimeofday(a0, a1);
l_membarrier:
  return a0 == 0 ? 0 : -(int64_t)EINVAL;
l_rseq:
  return cell_rseq(a0, a1, a2, a3);
l_uring_setup:
  return sys_io_uring_setup(a0, a1);
l_uring_enter:
  return sys_io_uring_enter(f, a0, a1, a2, a3, a4, a5);
l_uring_register:
  return sys_io_uring_register(a0, a1, a2, a3);
l_epoll_pwait2:
  return sys_epoll_pwait(f, a0, a1, a2, a3, a4, a5, true);
l_mincore:
  return sys_mincore(a0, a1, a2);
l_rt_sigqueueinfo:
  return sys_sigqueueinfo((int)a0, 0, (int)a1, a2);
l_rt_tgsigqueueinfo:
  return (int)a1 <= 0 ? -EINVAL : sys_sigqueueinfo((int)a0, (int)a1, (int)a2, a3);
l_pidfd_send_signal:
  return sys_pidfd_send_signal((int)a0, (int)a1, a2, (unsigned)a3);
l_waitid:
  return cell_waitid((int)a0, (int)a1, a2, (unsigned)a3, a4, f);
l_clone3:
  return sys_clone3(f, a0, a1);
l_copy_file_range:
  return sys_transfer(f, COPY_RANGE, a0, a1, a2, a3, a4, a5);
l_sendfile:
  return sys_transfer(f, SEND_FILE, a1, a2, a0, 0, a3, 0);
l_splice:
  return sys_transfer(f, SPLICE, a0, a1, a2, a3, a4, a5);
l_tee:
  return sys_transfer(f, TEE, a0, 0, a1, 0, a2, a3);
l_sendmmsg:
  return sys_sendmmsg(f, a0, a1, a2, a3);
l_recvmmsg:
  return sys_recvmmsg(f, a0, a1, a2, a3, a4);
l_timerfd_create:
  return sys_timerfd_create((int)a0, (unsigned)a1);
l_timerfd_settime:
  return sys_timerfd_settime((int)a0, (unsigned)a1, a2, a3);
l_timerfd_gettime:
  return sys_timerfd_gettime((int)a0, a1);
l_timer_create:
  return sys_timer_create(a0, a1, a2);
l_timer_gettime:
  return sys_timer_gettime(a0, a1);
l_timer_getoverrun:
  return sys_timer_getoverrun(a0);
l_timer_settime:
  return sys_timer_settime(a0, a1, a2, a3);
l_timer_delete:
  return sys_timer_delete(a0);
l_sched_setaffinity:
  return sys_sched_setaffinity(f, (int)a0, a2, a1);
l_getpriority:
  return sys_priority((int)a0, (int)a1, false, 0);
l_setpriority:
  return sys_priority((int)a0, (int)a1, true, (int)a2);
l_fadvise64:
  return sys_fadvise((int)a0, a1, a2, (int)a3);
l_openat2:
  return sys_openat2(f, a0, a1, a2, a3);
l_futex_waitv:
  return sys_futex_waitv(f, a0, a1, a2, a3, a4);
l_kcmp:
  return sys_kcmp((int)a0, (int)a1, (int)a2, a3, a4);
l_personality:
  return sys_personality((uint32_t)a0);
l_setns:
  return cell_setns((int)a0, (unsigned)a1);
l_mlock:
  return sys_mlock(a0, a1, 0, false);
l_munlock:
  return sys_mlock(a0, a1, 0, true);
l_mlock2:
  return sys_mlock(a0, a1, a2, false);
l_mlockall:
  return sys_mlockall(a0, false);
l_munlockall:
  return sys_mlockall(0, true);
l_fallocate:
  return sys_fallocate((int)a0, (unsigned)a1, a2, a3);
l_setxattr:
  return sys_xattr(XATTR_SET, 0, a0, a1, a2, a3, a4);
l_lsetxattr:
  return sys_xattr(XATTR_SET, 1, a0, a1, a2, a3, a4);
l_fsetxattr:
  return sys_xattr(XATTR_SET, 2, a0, a1, a2, a3, a4);
l_getxattr:
  return sys_xattr(XATTR_GET, 0, a0, a1, a2, a3, 0);
l_lgetxattr:
  return sys_xattr(XATTR_GET, 1, a0, a1, a2, a3, 0);
l_fgetxattr:
  return sys_xattr(XATTR_GET, 2, a0, a1, a2, a3, 0);
l_removexattr:
  return sys_xattr(XATTR_REMOVE, 0, a0, a1, 0, 0, 0);
l_lremovexattr:
  return sys_xattr(XATTR_REMOVE, 1, a0, a1, 0, 0, 0);
l_fremovexattr:
  return sys_xattr(XATTR_REMOVE, 2, a0, a1, 0, 0, 0);
l_process_vm_readv:
  return sys_process_vm_readv(a0, a1, a2, a3, a4, a5);
l_perf_event_open:
  return sys_perf_event_open(a0, a1, a2, a3, a4);
l_bpf:
  return sys_bpf(a0, a1, a2);
l_shmget:
  return sys_shmget(a0, a1, a2);
l_shmctl:
  return sys_shmctl(a0, a1, a2);
l_shmat:
  return sys_shmat(a0, a1, a2);
l_shmdt:
  return sys_shmdt(a0);
l_semget:
  return sys_semget(a0, a1, a2);
l_semctl:
  return sys_semctl(a0, a1, a2, a3);
l_semtimedop:
  return sys_semop(f, a0, a1, a2, a3);
l_semop:
  return sys_semop(f, a0, a1, a2, 0);
l_msgget:
  return sys_msgget(a0, a1);
l_msgctl:
  return sys_msgctl(a0, a1, a2);
l_msgrcv:
  return sys_msgrcv(f, a0, a1, a2, a3, a4);
l_msgsnd:
  return sys_msgsnd(f, a0, a1, a2, a3);
l_mq_open:
  return sys_mq_open(a0, a1, a2, a3);
l_mq_unlink:
  return sys_mq_unlink(a0);
l_mq_timedsend:
  return sys_mq_io(f, a0, a1, a2, a3, a4, true);
l_mq_timedreceive:
  return sys_mq_io(f, a0, a1, a2, a3, a4, false);
l_mq_notify:
  return sys_mq_notify(a0, a1);
l_mq_getsetattr:
  return sys_mq_attr(a0, a1, a2);
l_userfaultfd:
  return sys_userfaultfd(a0);
l_landlock_create_ruleset:
  return sys_landlock_create(a0, a1, a2);
l_landlock_add_rule:
  return sys_landlock_add(a0, a1, a2, a3);
l_landlock_restrict_self:
  return sys_landlock_restrict(a0, a1);
l_rt_sigpending:
  return sys_rt_sigpending(a0, a1);
l_unknown:
  cell_note_unsupported_syscall(nr);
  return -(int64_t)ENOSYS;
}
#pragma clang diagnostic pop
